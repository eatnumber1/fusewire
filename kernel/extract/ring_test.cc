// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Where a request goes on the ring (ring.h), of a small dev_uring.c with the
// shapes of the kernels' own, and of one change of it at a time.
#include "kernel/extract/ring.h"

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
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

constexpr std::string_view kTypes = R"(
typedef unsigned long size_t;
typedef unsigned long long u64;
unsigned long copy_to_user(void *to, const void *from, unsigned long n);
void *memset(void *s, int c, size_t n);
void *kvmalloc(size_t n);
int import_ubuf(void *to);
int io_buffer_register_bvec(void *cmd, void *bvs, unsigned n);
int warn(void);
void look(void *p);
struct fuse_in_header { unsigned len, opcode; u64 unique; u64 nodeid; };
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_arg { unsigned size; void *value; };
struct fuse_args {
  unsigned opcode; unsigned char in_numargs; _Bool in_pages:1; _Bool out_pages:1;
  _Bool zero_copy:1; struct fuse_in_arg in_args[4];
};
struct fuse_args_pages { struct fuse_args args; void **folios; unsigned num_folios; };
struct fuse_req { int flags; struct fuse_args *args;
                  struct { struct fuse_in_header h; } in; };
struct fuse_uring_ent_in_out { u64 flags; u64 commit_id; unsigned payload_sz; };
struct fuse_uring_req_header {
  char in_out[128]; char op_in[128]; struct fuse_uring_ent_in_out ring_ent_in_out;
};
struct fuse_ring_queue { _Bool zero_copy; int nr; };
struct fuse_ring_ent {
  struct fuse_uring_req_header *headers; void *payload; _Bool zero_copied;
  struct fuse_ring_queue *queue; void *cmd;
};
struct fuse_copy_state {
  struct fuse_req *req; void *iter; void *pg; _Bool write:1; _Bool is_uring:1;
  _Bool skip_folio_copy:1; struct { unsigned copied_sz; } ring;
};
int fuse_copy_one(struct fuse_copy_state *cs, void *val, unsigned size);
int fuse_copy_folios(struct fuse_copy_state *cs, unsigned nbytes, int zeroing);
)";

// v7.3's, whose two calls of copy_header_to_ring v6.18 has too.
constexpr std::string_view kRing = R"(
enum header_type { IN_OUT, OP, RING_ENT };
static int offset_of(enum header_type type) {
  switch (type) {
  case IN_OUT: return 0;
  case OP: return __builtin_offsetof(struct fuse_uring_req_header, op_in);
  case RING_ENT:
    return __builtin_offsetof(struct fuse_uring_req_header, ring_ent_in_out);
  default: warn(); return -22;
  }
}
static int copy_header_to_ring(struct fuse_ring_ent *ent, enum header_type type,
                               const void *header, size_t header_size) {
  int offset = offset_of(type);
  if (offset < 0) return offset;
  void *ring = (void *)ent->headers + offset;
  if (copy_to_user(ring, header, header_size)) { warn(); return -14; }
  return 0;
}
static void fuse_copy_init(struct fuse_copy_state *cs, _Bool write, void *iter) {
  memset(cs, 0, sizeof(*cs));
  cs->write = write;
  cs->iter = iter;
}
static void fuse_copy_finish(struct fuse_copy_state *cs) {
  if (cs->pg) look(cs->pg);
  cs->pg = ((void *)0);
}
static int fuse_copy_args(struct fuse_copy_state *cs, unsigned numargs,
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
static _Bool can_zero_copy_req(struct fuse_ring_ent *ent, struct fuse_req *req) {
  struct fuse_args *args = req->args;
  if (!ent->queue->zero_copy || !args->zero_copy) return 0;
  if (args->opcode != 15 && args->opcode != 16) return 0;
  return args->in_pages || args->out_pages;
}
static int set_up_zero_copy(struct fuse_ring_ent *ent, struct fuse_req *req) {
  struct fuse_args_pages *ap = (struct fuse_args_pages *)req->args;
  void **bvs = kvmalloc(ap->num_folios);
  if (!bvs) return -12;
  for (int i = 0; i < ap->num_folios; i++) bvs[i] = ap->folios[i];
  int err = io_buffer_register_bvec(ent->cmd, bvs, ap->num_folios);
  if (err) return err;
  ent->zero_copied = 1;
  return 0;
}
static int setup_fuse_copy_state(struct fuse_copy_state *cs, struct fuse_req *req,
                                 struct fuse_ring_ent *ent, void **iter) {
  int err = import_ubuf(iter);
  if (err) return err;
  fuse_copy_init(cs, 1, iter);
  if (ent->zero_copied) cs->skip_folio_copy = 1;
  cs->is_uring = 1;
  cs->req = req;
  return 0;
}
static int args_to_ring(struct fuse_req *req, struct fuse_ring_ent *ent) {
  struct fuse_copy_state cs;
  struct fuse_args *args = req->args;
  struct fuse_in_arg *in_args = args->in_args;
  int num_args = args->in_numargs;
  int err;
  void *iter;
  struct fuse_uring_ent_in_out ent_in_out = {
    .flags = 0,
    .commit_id = req->in.h.unique,
  };
  if (can_zero_copy_req(ent, req)) {
    ent_in_out.flags |= (1 << 0);
    err = set_up_zero_copy(ent, req);
    if (err) return err;
  }
  err = setup_fuse_copy_state(&cs, req, ent, &iter);
  if (err) return err;
  if (num_args > 0) {
    if (args->in_args[0].size > 0) {
      err = copy_header_to_ring(ent, OP, in_args->value, in_args->size);
      if (err) return err;
    }
    in_args++;
    num_args--;
  }
  err = fuse_copy_args(&cs, num_args, args->in_pages, (struct fuse_arg *)in_args, 0);
  fuse_copy_finish(&cs);
  if (err) return err;
  ent_in_out.payload_sz = cs.ring.copied_sz;
  return copy_header_to_ring(ent, RING_ENT, &ent_in_out, sizeof(ent_in_out));
}
static int copy_to_ring(struct fuse_ring_ent *ent, struct fuse_req *req) {
  struct fuse_in_header in_header;
  if (req->in.h.unique == 0) return -22;
  int err = args_to_ring(req, ent);
  if (err) return err;
  in_header = req->in.h;
  return copy_header_to_ring(ent, IN_OUT, &in_header, sizeof(in_header));
}
)";

// The rows of a dev_uring.c of `code`.
std::vector<std::string> RowsOf(std::string_view code,
                                std::string_view types = kTypes) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      absl::StrCat(types, code), {"-std=gnu11"}, "/src/fs/fuse/dev_uring.c");
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return RingRows("k", contexts, "/src");
}

// `text` with its one `from` made `to`.
std::string With(std::string_view text, std::string_view from,
                 std::string_view to) {
  std::string changed(text);
  EXPECT_EQ(absl::StrReplaceAll({{from, to}}, &changed), 1) << from;
  return changed;
}

constexpr std::string_view kDerived =
    "k ring fs/fuse/dev_uring.c:copy_to_ring | in_out=in.h | "
    "op_in=in_args[0], where it has a size | payload=in_args[1] and on, the "
    "last by pages with in_pages | "
    "ring_ent_in_out=commit_id:in.h.unique,flags:0 | zero copy=";
constexpr std::string_view kZeroCopy =
    "flags:1, and a registered buffer in the place of the pages";

// Changes of kRing, one at a time: what, to what, and why that is refused.
using Changes = std::vector<
    std::tuple<std::string_view, std::string_view, std::string_view>>;

void ExpectRefused(const Changes &changes) {
  for (const auto &[from, to, why] : changes) {
    EXPECT_THAT(RowsOf(With(kRing, from, to)),
                ElementsAre(AllOf(HasSubstr(" not derived: where a request "
                                            "goes on the ring: "),
                                  HasSubstr(why))))
        << from << " -> " << to;
  }
}

void ExpectDerived(
    const std::vector<std::pair<std::string_view, std::string_view>> &changes) {
  for (const auto &[from, to] : changes) {
    EXPECT_THAT(RowsOf(With(kRing, from, to)),
                ElementsAre(absl::StrCat(kDerived, kZeroCopy)))
        << from << " -> " << to;
  }
}

TEST(RingTest, EachPartHasItsPlace) {
  EXPECT_THAT(RowsOf(kRing), ElementsAre(absl::StrCat(kDerived, kZeroCopy)));
}

// v6.14's to v7.1's copies the header itself, and keeps in an int how many
// bytes were left.
TEST(RingTest, TheHeaderMayBeCopiedAsItIs) {
  constexpr std::string_view kBefore =
      "  in_header = req->in.h;\n"
      "  return copy_header_to_ring(ent, IN_OUT, &in_header, "
      "sizeof(in_header));\n";
  constexpr std::string_view kAsItIs =
      "  err = copy_to_user(&ent->headers->in_out, &req->in.h, "
      "sizeof(req->in.h));\n"
      "  if (err) { err = -14; return err; }\n"
      "  return 0;\n";
  EXPECT_THAT(RowsOf(With(kRing, kBefore, kAsItIs)),
              ElementsAre(absl::StrCat(kDerived, kZeroCopy)));
  // One that is too small for the number may be 0 where some were left.
  std::string narrow =
      With(kAsItIs, "  err = copy_to_user", "  short left = copy_to_user");
  narrow = With(narrow, "if (err)", "if (left)");
  EXPECT_THAT(RowsOf(With(kRing, kBefore, narrow)),
              ElementsAre(HasSubstr("it copies ")));
}

TEST(RingTest, AKernelWithNoZeroCopyHasNone) {
  std::string code =
      With(kRing, "!ent->queue->zero_copy || !args->zero_copy", "1");
  code = With(code, "  if (ent->zero_copied) cs->skip_folio_copy = 1;\n", "");
  std::string types = With(kTypes, "  _Bool zero_copy:1; ", "  ");
  EXPECT_THAT(RowsOf(code, With(types, "  _Bool skip_folio_copy:1; ", "  ")),
              ElementsAre(absl::StrCat(kDerived, "-")));
}

TEST(RingTest, AKernelWithNoRingHasNoRow) {
  EXPECT_THAT(RowsOf(""), IsEmpty());
  EXPECT_THAT(RowsOf("int f(struct fuse_req *req, void *to) {"
                     "  return copy_to_user(to, &req->in.h, 8); }"),
              IsEmpty());
}

TEST(RingTest, HowItIsWrittenDoesNotMatter) {
  ExpectDerived({
      {"    in_args++;\n    num_args--;\n",
       "    in_args = &args->in_args[1];\n    num_args = num_args - 1;\n"},
      {"    in_args++;\n    num_args--;\n",
       "    in_args += 0;\n    in_args = args->in_args + 1;\n    "
       "--num_args;\n"},
      {"in_args->value, in_args->size)",
       "args->in_args[0].value, args->in_args[0].size)"},
      {"  if (num_args > 0) {\n", "  if (args->in_numargs >= 1) {\n"},
      {"  if (num_args > 0) {\n", "  if (0 < num_args) {\n"},
      {"i == numargs - 1 && argpages", "argpages && i + 1 == numargs"},
      {"i == numargs - 1 && argpages", "argpages && numargs <= i + 1"},
      {"&in_header, sizeof(in_header)", "&req->in.h, sizeof(req->in.h)"},
      {"  case OP: return", "  case OP: warn(); return"},
      {"flags |= (1 << 0)", "flags = 1"},
      {"    .flags = 0,\n", ""},
      {"  int err = import_ubuf(iter);\n",
       "  int err = import_ubuf(iter);\n  look(ent->payload);\n"},
      {"  int err = import_ubuf(iter);\n",
       "  static int seen; seen++; if (!seen) return -5;\n"
       "  __asm__(\"\" : : \"r\"(iter));\n"
       "  __attribute__((cleanup(look))) int held = 0;\n"
       "  int err = import_ubuf(iter);\n"},
      {"  int err = import_ubuf(iter);\n",
       "  int n = 3;\n"
       "  switch (n) { case 1: return 0; default: look(iter); }\n"
       "  int err = import_ubuf(iter);\n"},
      // Each value has its case.
      {"  default: warn(); return -22;\n  }\n", "  }\n  return -22;\n"},
  });
}

TEST(RingTest, APartInAnotherPlaceIsRefused) {
  ExpectRefused({
      {"  case OP: return __builtin_offsetof(struct fuse_uring_req_header, "
       "op_in);",
       "  case OP: return 0;", "it copies in_out=in_args[0], "},
      {"(void *)ent->headers + offset", "ent->payload + offset",
       "to where is not"},
      {"  case IN_OUT: return 0;", "  case IN_OUT: return 8;",
       "to where is not"},
      {"    in_args++;\n    num_args--;\n", "", "payload=in_args[0]"},
      {"    in_args++;\n", "", "payload=in_args[0]"},
      {"    num_args--;\n", "", "it copies"},
      {"    in_args++;\n    num_args--;\n",
       "    if (warn()) { in_args++; num_args--; }\n", "; or "},
      {"if (args->in_args[0].size > 0) {", "if (num_args > 1) {",
       "of 1 arguments, it copies ring_ent_in_out"},
      {"in_args->value, in_args->size)", "in_args[1].value, in_args[1].size)",
       "of 1 arguments: "},
      {"in_args->value, in_args->size)", "in_args->value, in_args[1].size)",
       "what is not followed"},
      {"in_args->value, in_args->size)", "in_args->value + 8, in_args->size)",
       "what is not followed"},
      {"i < numargs", "i + 1 < numargs", "of 2 arguments, it copies op_in"},
      {"i == numargs - 1 && argpages", "i == 0 && argpages", "with pages"},
      {"i == numargs - 1 && argpages", "i == numargs - 1", "payload=pages"},
      {"fuse_copy_folios(cs, arg->size, zeroing)",
       "fuse_copy_folios(cs, 4096, zeroing)", "what is not followed"},
      {"arg->value, arg->size)", "arg->value, args->size)",
       "what is not followed"},
      {".commit_id = req->in.h.unique", ".commit_id = req->in.h.nodeid",
       "what is not followed"},
      {"    .flags = 0,\n", "    .flags = 2,\n", "flags:2"},
      {"&in_header, sizeof(in_header)", "&in_header, 8",
       "what is not followed"},
      {"  in_header = req->in.h;\n", "", "what is not followed"},
      {"IN_OUT, &in_header", "RING_ENT, &in_header", "ring_ent_in_out=in.h"},
      {"RING_ENT, &ent_in_out, sizeof(ent_in_out)", "RING_ENT, &cs, sizeof(cs)",
       "what is not followed"},
      {"in_args->value, in_args->size)", "((void *)0), in_args->size)",
       "what is not followed"},
      // Which case it is is not known.
      {"(ent, OP, in_args", "(ent, 7, in_args", "; or "},
      {"  case OP: return", "  case 1 ... 1: return", "it copies"},
  });
}

TEST(RingTest, APartThatIsLeftOutIsRefused) {
  ExpectRefused({
      {"  return copy_header_to_ring(ent, RING_ENT, &ent_in_out, "
       "sizeof(ent_in_out));",
       "  return 0;", "it copies in_out=in.h"},
      {"  return copy_header_to_ring(ent, RING_ENT, &ent_in_out, "
       "sizeof(ent_in_out));",
       "  copy_header_to_ring(ent, RING_ENT, &ent_in_out, "
       "sizeof(ent_in_out)); return 0;",
       "; or "},
      {"  if (offset < 0) return offset;\n",
       "  if (offset < 0 || warn()) return 0;\n", "; or "},
  });
}

TEST(RingTest, ZeroCopyIsToldFromTheOther) {
  ExpectRefused({
      {"    ent_in_out.flags |= (1 << 0);\n", "", "by zero copy, it copies"},
      {"    ent_in_out.flags |= (1 << 0);\n",
       "    ent_in_out.flags |= (1 << 1);\n", "flags:2"},
      {"  if (ent->zero_copied) cs->skip_folio_copy = 1;\n", "",
       "buffer=pages"},
      // The bits of one byte are told apart.
      {"  if (ent->zero_copied) cs->skip_folio_copy = 1;\n",
       "  if (ent->zero_copied) cs->is_uring = 1;\n", "buffer=pages"},
      {"  if (ent->zero_copied) cs->skip_folio_copy = 1;\n",
       "  cs->skip_folio_copy = 1;\n", "with pages, it copies"},
      {"  if (ent->zero_copied) cs->skip_folio_copy = 1;\n",
       "  cs->skip_folio_copy = warn();\n", "whether it copies the pages"},
      {"fuse_copy_init(cs, 1, iter)", "fuse_copy_init(cs, 0, iter)",
       "it may copy to the request"},
      {"fuse_copy_init(cs, 1, iter)", "fuse_copy_init(cs, warn(), iter)",
       "it may copy to the request"},
      {"  memset(cs, 0, sizeof(*cs));\n", "", "whether it copies the pages"},
      {"  memset(cs, 0, sizeof(*cs));\n", "  memset(cs, 0, 8);\n",
       "whether it copies the pages"},
      {"  memset(cs, 0, sizeof(*cs));\n", "  memset(cs, 1, sizeof(*cs));\n",
       "whether it copies the pages"},
      {"  ent->zero_copied = 1;\n", "", "buffer=pages"},
      {"fuse_copy_args(&cs,", "fuse_copy_args(ent->cmd,",
       "whether it copies the pages"},
      {"  if (err) return err;\n  ent->zero_copied = 1;\n",
       "  ent->zero_copied = 1;\n", "; or "},
      {"!ent->queue->zero_copy || !args->zero_copy", "!args->out_pages",
       "it copies buffer=pages"},
  });
}

TEST(RingTest, WhatIsNotFollowedIsRefused) {
  ExpectRefused({
      {"  if (req->in.h.unique == 0) return -22;\n", "  look(req);\n",
       "gives a request to look"},
      {"  if (req->in.h.unique == 0) return -22;\n", "  look(req->args);\n",
       "gives a request to look"},
      {"  if (req->in.h.unique == 0) return -22;\n",
       "  req->args->in_numargs = 1;\n", "stores in a request"},
      {"  if (req->in.h.unique == 0) return -22;\n",
       "  req->in.h.unique = 1;\n", "stores in a request"},
      {"  if (req->in.h.unique == 0) return -22;\n",
       "  if (warn()) return copy_to_ring(ent, req);\n", "which calls it"},
      // What has the entry may change it.
      {"  int err = import_ubuf(iter);\n",
       "  int err = import_ubuf(iter);\n  look(ent);\n", "it copies"},
      // A part is all of it and no more.
      {"in_args->value, in_args->size)", "in_args->value, in_args->size + 8)",
       "what is not followed"},
      {"arg->value, arg->size)", "arg->value, arg->size + 8)",
       "what is not followed"},
      {"fuse_copy_folios(cs, arg->size, zeroing)",
       "fuse_copy_folios(cs, arg->size + 8, zeroing)", "what is not followed"},
      {".commit_id = req->in.h.unique", ".commit_id = req->in.h.unique + 1",
       "what is not followed"},
      {"RING_ENT, &ent_in_out, sizeof(ent_in_out)", "RING_ENT, &ent_in_out, 8",
       "what is not followed"},
      // One more, in a type that has no room for it, is 0 for some.
      {"arg->value, arg->size)",
       "arg->value, (unsigned)((size_t)(arg->size + 1) - 1))",
       "what is not followed"},
  });
}

// The start of copy_to_ring, and what follows the copies of the arguments.
constexpr std::string_view kStart =
    "  if (req->in.h.unique == 0) return -22;\n";
constexpr std::string_view kEnd = "  in_header = req->in.h;\n";

TEST(RingTest, WhatIsNotTheFieldOrItsCopyIsRefused) {
  ExpectRefused({
      // Some of a field is not the field.
      {"in_args->value, in_args->size)",
       "in_args->value, *(unsigned char *)&in_args->size)",
       "what is not followed"},
      {".commit_id = req->in.h.unique",
       ".commit_id = *(unsigned *)&req->in.h.unique", "what is not followed"},
      {"arg->value, arg->size)",
       "(void *)(size_t)*(unsigned *)&arg->value, arg->size)",
       "what is not followed"},
      {"(void *)ent->headers + offset",
       "(void *)(size_t)*(unsigned *)&ent->headers + offset",
       "to where is not"},
      {"= req->args;\n  struct fuse_in_arg",
       "= (void *)(size_t)*(unsigned *)&req->args;\n  struct fuse_in_arg",
       "it copies"},
      // A record that changed is no more the copy.
      {kEnd, "  in_header = req->in.h;\n  in_header.nodeid = 5;\n",
       "what is not followed"},
      {kEnd, "  in_header = req->in.h;\n  in_header.unique = 5;\n",
       "what is not followed"},
      {kEnd, "  in_header = req->in.h;\n  in_header.len++;\n",
       "what is not followed"},
      {kEnd, "  in_header = req->in.h;\n  look(&in_header);\n",
       "what is not followed"},
      {kEnd, "  in_header = req->in.h;\n  ((char *)&in_header)[warn()] = 1;\n",
       "what is not followed"},
  });
}

TEST(RingTest, ANumberHasWhatFitsInItsType) {
  for (std::string_view returns :
       {"int n = 256; unsigned char d = n; if (!d)",
        "unsigned u = -1; if (u > 5)", "unsigned one = 1; if (-one > 5)",
        "unsigned char c = 255; c++; if (!c)",
        "unsigned char c = 0; c |= 256; if (!c)",
        "unsigned zero = 0; if (zero - 1 > 5)",
        "_Bool b = 0; b |= 2; if (b == 1)",
        "struct { unsigned bit:1; } s = { 0 }; s.bit |= 2; if (!s.bit)",
        "struct { unsigned bit:1; } s = { 1 }; s.bit++; if (!s.bit)",
        "struct { unsigned bit:1; } s = { 0 }; if (!(s.bit = 2))",
        "u64 most = -1; if (most)", "u64 top = 1ull << 63; if (top)"}) {
    ExpectRefused(
        {{kStart, absl::StrCat("  ", returns, " return 0;\n"), "it copies"}});
  }
  // Where there is no argument, there is one less than none.
  ExpectRefused(
      {{"    in_args++;\n    num_args--;\n  }\n",
        "  }\n  in_args++;\n  num_args--;\n", "what is not followed"}});
}

TEST(RingTest, AStoreOfAnotherSizeChangesWhatItIsOver) {
  for (std::string_view returns :
       {"made.a = 0; *(unsigned *)&made = 1; if (made.a)",
        "*(unsigned *)&made = 1; if (made.a)",
        "*(unsigned *)&made = 65536; if (made.b)",
        "made.b = 1; if (*(unsigned *)&made)",
        "*(unsigned char *)&made = 1; if (made.bit)",
        "((char *)&made)[warn()] = 1; if (made.a)",
        "look(&made); if (made.a)"}) {
    ExpectRefused(
        {{kStart,
          absl::StrCat("  struct { union { struct { unsigned short a, b; };"
                       " unsigned bit:1; }; } made = { 0 }; ",
                       returns, " return 0;\n"),
          "it copies"}});
  }
  ExpectRefused({
      {kEnd, "  in_header = req->in.h;\n  *(unsigned *)&ent->headers = 0;\n",
       "to where is not"},
      {kEnd,
       "  in_header = req->in.h;\n  ((unsigned *)&ent->headers)[1] = 0;\n",
       "to where is not"},
  });
  // What it is not over stays, and what is stored over it is known again.
  ExpectDerived({
      {kStart,
       "  struct { u64 a; unsigned b, c; } made = { 0 };\n"
       "  made.b = 1; if (made.a || made.c) return 0;\n"
       "  look(&made); made.c = 0; if (made.c) return 0;\n"},
  });
}

TEST(RingTest, WhatIsCopiedStaysAsItIs) {
  ExpectRefused({
      {kEnd, "  in_header = req->in.h;\n  look(ent->headers);\n",
       "gives the ring's memory to look"},
      {kEnd, "  in_header = req->in.h;\n  look(&ent->headers->op_in);\n",
       "gives the ring's memory to look"},
      {kEnd, "  in_header = req->in.h;\n  look(ent->payload);\n",
       "gives the ring's memory to look"},
      {kEnd,
       "  in_header = req->in.h;\n  __asm__(\"\" : : \"r\"(ent->headers));\n",
       "gives the ring's memory to assembly"},
      {kEnd, "  in_header = req->in.h;\n  ent->headers->op_in[0] = 1;\n",
       "stores in the ring's memory"},
      {kEnd,
       "  in_header = req->in.h;\n"
       "  struct { void *in; } leads = { ent->headers }; look(&leads);\n",
       "gives the ring's memory to look"},
      {kStart, "  __asm__(\"\" : : \"r\"(req->args));\n",
       "gives a request to assembly"},
      {kStart, "  struct { void *in; } leads = { req }; look(&leads);\n",
       "gives a request to look"},
      {kStart, "  ((char *)req->args)[warn()] = 1;\n", "stores in a request"},
  });
}

// v7.3's payload is an iovec.
TEST(RingTest, ThePayloadOfAnIovecIsWhereItLeads) {
  std::string types = With(kTypes, "struct fuse_ring_ent {",
                           "struct iovec { void *iov_base; size_t iov_len; };\n"
                           "struct fuse_ring_ent {");
  types = With(types, "void *payload;", "struct iovec payload;");
  EXPECT_THAT(RowsOf(kRing, types),
              ElementsAre(absl::StrCat(kDerived, kZeroCopy)));
  EXPECT_THAT(
      RowsOf(With(kRing, kEnd,
                  "  in_header = req->in.h;\n  look(ent->payload.iov_base);\n"),
             types),
      ElementsAre(HasSubstr("gives the ring's memory to look")));
}

TEST(RingTest, PartsWithoutTheHeaderAreRefused) {
  EXPECT_THAT(
      RowsOf(
          absl::StrCat(kRing,
                       "int more(struct fuse_ring_ent *ent, "
                       "struct fuse_req *req) {"
                       "  return copy_to_user(ent->payload, req->args, 8); }")),
      ElementsAre(
          absl::StrCat(kDerived, kZeroCopy),
          HasSubstr("more not derived: where a request goes on the "
                    "ring: it copies some of one, and not its header")));
}

// Nor is one followed that has the request by its entry alone.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(RingTest, ACopyOfAnEntryAloneIsRefused) {
  EXPECT_THAT(
      RowsOf(absl::StrCat(kRing,
                          "int more(struct fuse_ring_ent *ent) {"
                          "  return copy_to_user(ent->payload, ent->cmd, 8); "
                          "}")),
      ElementsAre(
          absl::StrCat(kDerived, kZeroCopy),
          HasSubstr("more not derived: where a request goes on the ring: it "
                    "copies to the ring, and no request is given to it")));
}

TEST(RingTest, AStructThatIsNotAsItWasKnownIsRefused) {
  // The struct as it was, as it is, and the code's names for its fields.
  using Names = std::vector<std::pair<std::string_view, std::string_view>>;
  for (const auto &[from, to, names] :
       std::vector<std::tuple<std::string_view, std::string_view, Names>>{
           {"in_args[4]", "*in_args", {}},
           {"u64 unique;", "u64 id;", {{"in.h.unique", "in.h.id"}}},
           {"*headers;", "*parts;", {{"ent->headers", "ent->parts"}}},
           {"void *payload;", "void *buffer;", {}},
           {"struct fuse_in_arg { unsigned size;",
            "struct fuse_in_arg { unsigned bytes;",
            {{"in_args[0].size", "in_args[0].bytes"},
             {"in_args->size", "in_args->bytes"}}},
           {"struct fuse_args *args;", "void *args;", {}}}) {
    std::string code = std::string(kRing);
    absl::StrReplaceAll(names, &code);
    EXPECT_THAT(RowsOf(code, With(kTypes, from, to)),
                ElementsAre(HasSubstr("not derived")))
        << from;
  }
}

// A bit-field may have room for less than what it is made with.
TEST(RingTest, ABitFieldHasWhatFitsInIt) {
  auto with = [&](std::string_view made) {
    return RowsOf(With(kRing, kStart,
                       absl::StrCat("  struct { unsigned bit:1; } made = { ",
                                    made, " };  if (made.bit) return 0;\n")));
  };
  EXPECT_THAT(with("0"), ElementsAre(absl::StrCat(kDerived, kZeroCopy)));
  // 2 is 0 there, so whether it returns is not known.
  EXPECT_THAT(with("2"), ElementsAre(HasSubstr("; or ")));
}

}  // namespace
}  // namespace dcfs

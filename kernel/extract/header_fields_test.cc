// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What is put in a request's header (header_fields.h), of a small dev.c with
// the shapes of the kernels' own, and of one change of it at a time.
#include "kernel/extract/header_fields.h"

#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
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
using ::testing::Not;

constexpr std::string_view kDev = R"(
# 1 "fs/fuse/dev.c"
int ask(void);
void look(void *p);
void done(int (*own)[2]);
extern int limit;
unsigned long copy_to_user(void *to, const void *from, unsigned long n);
struct fuse_in_header { unsigned len, opcode; unsigned long unique;
                        unsigned short total_extlen; };
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_arg { unsigned size; void *value; };
struct fuse_args { unsigned opcode; unsigned short in_numargs; _Bool is_ext;
                   struct fuse_in_arg in_args[4]; };
struct fuse_req { struct fuse_args *args; struct fuse_args *other;
                  struct { struct fuse_in_header h; } in; };
struct fuse_copy_state { struct fuse_req *req; _Bool write; void *iter; };
void fuse_copy_init(struct fuse_copy_state *cs, _Bool write, void *iter)
{
  cs->write = write;
  cs->iter = iter;
}
int fuse_copy_one(struct fuse_copy_state *cs, void *val, unsigned size)
{
  return cs->write && val ? size : 0;
}
unsigned int fuse_len_args(unsigned int numargs, struct fuse_arg *args)
{
  unsigned nbytes = 0;
  unsigned i;
  for (i = 0; i < numargs; i++)
    nbytes += args[i].size;
  return nbytes;
}
void to_req(struct fuse_req *req, struct fuse_args *args)
{
  req->in.h.opcode = args->opcode;
  req->args = args;
  if (args->is_ext)
    req->in.h.total_extlen = args->in_args[1].size / 8;
}
void send_one(struct fuse_req *req)
{
  req->in.h.len = sizeof(struct fuse_in_header) +
    fuse_len_args(req->args->in_numargs,
                  (struct fuse_arg *) req->args->in_args);
  look(req);
}
void number(struct fuse_req *req, unsigned long n)
{
  if (n)
    req->in.h.unique = n;
  else
    req->in.h.unique = 1;
  req->in.h.unique |= 1UL << 63;
}
int read(struct fuse_req *req, struct fuse_copy_state *cs)
{
  struct fuse_in_header copied = req->in.h;
  struct fuse_in_header own;
  own.len = 7;
  look(&copied);
  if (copy_to_user(cs->iter, &req->in.h, sizeof(req->in.h))) return -14;
  if (req->in.h.len > 4096)
    return sizeof(req->in.h);
  return fuse_copy_one(cs, &req->in.h, sizeof(req->in.h));
}
int top(struct fuse_req *req, void *to)
{
  struct fuse_copy_state cs;
  fuse_copy_init(&cs, 1, to);
  return read(req, &cs);
}
)";

constexpr std::string_view kOpcode =
    "k fs/fuse/dev.c:to_req header opcode as `args->opcode`";
constexpr std::string_view kLength =
    "k fs/fuse/dev.c:send_one header len is 24 and the size of each argument";

std::vector<std::string> RowsOf(std::string_view source) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(source, {"-x", "c", "-std=gnu11"}, "dev.i");
  EXPECT_TRUE(unit.ok()) << unit.status();
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return HeaderRows("k", contexts, "");
}

std::vector<std::string> RowsWith(std::string_view from, std::string_view to) {
  EXPECT_THAT(kDev, HasSubstr(from));
  return RowsOf(absl::StrReplaceAll(kDev, {{from, to}}));
}

TEST(HeaderFieldsTest, EachStoreInARequestsHeaderHasARow) {
  EXPECT_THAT(
      RowsOf(kDev),
      ElementsAre(kOpcode,
                  "k fs/fuse/dev.c:to_req header total_extlen as "
                  "`args->in_args[1].size / 8`",
                  kLength,
                  "k fs/fuse/dev.c:number header unique as `n` or `1` or "
                  "`|= 1UL << 63`"));
}

TEST(HeaderFieldsTest, ALengthMayBeMadeInOtherWays) {
  for (std::string_view is :
       {"  for (i = numargs; i > 0; i--)\n    nbytes += args[i - 1].size;",
        "  for (i = 0; i < numargs; i++)\n    nbytes = args[i].size + nbytes;",
        "  int own[2] __attribute__((cleanup(done))); own[ask()] = limit;"
        " asm volatile(\"\" : : \"r\"(numargs));"
        " for (i = 0; i < numargs; i++) nbytes += args[i].size;",
        "  look(&i); for (i = 0; i < numargs; ++i)"
        " { unsigned one = args[i].size; nbytes += one; }"}) {
    EXPECT_THAT(
        RowsWith("  for (i = 0; i < numargs; i++)\n    nbytes += args[i].size;",
                 is),
        Contains(kLength))
        << is;
  }
}

// A length that is not the size of all is an error.
TEST(HeaderFieldsTest, AnotherLengthIsRefused) {
  using Change = std::pair<std::string_view, std::string_view>;
  for (const auto &[from, to] : std::initializer_list<Change>{
           {"i = 0; i < numargs", "i = 1; i < numargs"},
           {"i < numargs", "i + 1 < numargs"},
           {"i < numargs", "i <= numargs"},
           {"args[i].size", "args[0].size"},
           {"nbytes += args[i]", "nbytes -= args[i]"},
           {"nbytes += args[i]", "nbytes = args[i]"},
           {"nbytes += args[i].size", "if (ask()) nbytes += args[i].size"},
           {"nbytes = 0", "nbytes = 8"},
           {"nbytes = 0", "nbytes = ask()"},
           {"  return nbytes", "  look(&nbytes); return nbytes"},
           {"sizeof(struct fuse_in_header) +", ""},
           {"req->args->in_numargs", "req->other->in_numargs"},
           {"req->args->in_numargs", "2"},
           {"*) req->args->in_args", "*) req->other->in_args"},
           {"*) req->args->in_args", "*) &req->args->in_args[1]"},
           {"sizeof(struct fuse_in_header) +", "req->args->opcode +"},
           {"sizeof(struct fuse_in_header) +",
            "sizeof(struct fuse_in_header) + req->args->in_args[0].size - "
            "req->args->in_args[0].size + "},
           {"  return nbytes", "  return fuse_len_args(numargs, args)"},
           {"  req->in.h.len = sizeof",
            "  req->args = req->other; req->in.h.len = sizeof"},
           {"  req->in.h.len = sizeof",
            "  req->args->in_args[0].size = 1; req->in.h.len = sizeof"},
           {"  req->in.h.len = sizeof",
            "  if (ask()) req->in.h.len = 24; else req->in.h.len = sizeof"},
       }) {
    EXPECT_THAT(RowsWith(from, to),
                AllOf(Contains(HasSubstr("send_one header not derived: ")),
                      Not(Contains(kLength))))
        << from << " -> " << to;
  }
}

// Other ways to change a header are not followed, and say so.
TEST(HeaderFieldsTest, AnotherUseOfAHeaderIsRefused) {
  using Use = std::pair<std::string_view, std::string_view>;
  for (const auto &[is, why] : std::initializer_list<Use>{
           {"look(&req->in.h);", "its header is used as `&req->in.h`"},
           {"struct fuse_in_header *h = &req->in.h; look(h);",
            "its header is used as `&req->in.h`"},
           {"copy_to_user(&req->in.h, args, 8);",
            "its header is used as `&req->in.h`"},
           {"look(&req->in.h.len);", "`&req->in.h.len`"},
           {"look(&req->in);", "`&req->in`"},
           {"req->in.h.opcode++;", "`req->in.h.opcode++`"},
           {"struct fuse_in_header h; req->in.h = h;", "`req->in.h = h`"},
       }) {
    EXPECT_THAT(RowsWith("  req->args = args;", is),
                Contains(AllOf(HasSubstr("to_req header not derived: "),
                               HasSubstr(why))))
        << is;
  }
}

// v7.2's ring gives the header to a function of its own, which copies from it.
// No proof: the input is the kernel's C code. None tried.
TEST(HeaderFieldsTest, AFunctionMayCopyFromTheHeaderItIsGiven) {
  using Body = std::pair<std::string_view, bool>;
  for (const auto &[body, copies] : std::initializer_list<Body>{
           {"return copy_to_user(to, from, n);", true},
           {"if (n > 1) return put(to, (from), n / 2);"
            " return copy_to_user(to, (const char *) from, n);",
            true},
           {"return n;", true},
           {"look((void *) from); return copy_to_user(to, from, n);", false},
           {"const void *own = from; return copy_to_user(to, own, n);", false},
           {"return copy_to_user((void *) from, to, n);", false},
       }) {
    std::vector<std::string> rows = RowsOf(absl::StrReplaceAll(
        kDev,
        {{"void to_req(", absl::StrCat("int put(void *to, const void *from, "
                                       "unsigned long n)\n{\n",
                                       body, "\n}\nvoid to_req(")},
         {"  req->args = args;",
          "put(args, &req->in.h, sizeof(req->in.h));"}}));
    EXPECT_EQ(absl::c_none_of(rows,
                              [](std::string_view row) {
                                return absl::StrContains(
                                    row, "to_req header not derived: ");
                              }),
              copies)
        << body;
  }
}

// fuse_copy_one stores in the header unless the state is shown to be one that
// copies to the daemon.
constexpr std::string_view kTaken =
    "read header not derived: its header is used as `&req->in.h`";

// No proof: the input is the kernel's C code. None tried.
TEST(HeaderFieldsTest, AHeaderIsOnlyCopiedToTheDaemon) {
  EXPECT_THAT(RowsOf(kDev), Not(Contains(HasSubstr(kTaken))));
  // The header is no state, and a state comes from a caller.
  EXPECT_THAT(RowsWith("return fuse_copy_one(cs, &req->in.h, ",
                       "return fuse_copy_one((void *)&req->in.h, cs, "),
              Contains(HasSubstr(kTaken)));
  EXPECT_THAT(RowsWith("  return read(req, &cs);", "  return 0;"),
              Contains(HasSubstr(kTaken)));
  EXPECT_THAT(RowsWith("  return read(req, &cs);", "  return read(req, to);"),
              Contains(HasSubstr(kTaken)));
  constexpr std::string_view kMakers = R"(
extern struct fuse_copy_state kept;
extern void (*set)(struct fuse_copy_state *cs, _Bool write, void *iter);
void *memset(void *p, int byte, unsigned long size);
void clean(struct fuse_copy_state *cs, int way)
{ memset(cs, 0, sizeof(*cs)); cs->write = way; }
void spoil(struct fuse_copy_state *cs, int way)
{ cs->write = way; memset(cs, 0, sizeof(*cs)); }
void some(struct fuse_copy_state *cs, int way) { if (way) cs->write = way; }
void early(struct fuse_copy_state *cs, int way)
{ if (!way) return; cs->write = way; }
void past(struct fuse_copy_state *cs, int way)
{ if (!way) goto out; cs->write = way; out:; }
void second(int way, struct fuse_copy_state *cs) { cs->write = way; }
void more(struct fuse_copy_state *cs, ...) { cs->write = 1; }
int top()";
  constexpr std::string_view kMade =
      "  struct fuse_copy_state cs;\n  fuse_copy_init(&cs, 1, to);\n";
  using Maker = std::pair<std::string_view, bool>;
  for (const auto &[body, shown] : std::initializer_list<Maker>{
           {"struct fuse_copy_state cs; clean(&cs, 1);", true},
           {"struct fuse_copy_state cs; if (!to) return 1;"
            " fuse_copy_init(&cs, 1, to); cs.req = req;"
            " if (cs.write) look(to);",
            true},
           // It copies from the daemon, or may.
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 0, to);", false},
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, limit, to);",
            false},
           {"struct fuse_copy_state cs; clean(&cs, 1); clean(&cs, 0);", false},
           // It is made in another way, or not at all.
           {"struct fuse_copy_state cs;", false},
           {"struct fuse_copy_state cs = {};", false},
           {"struct fuse_copy_state cs = {.iter = to};", false},
           {"struct fuse_copy_state cs = {.write = 1};", false},
           {"struct fuse_copy_state cs; cs = kept;", false},
           {"struct fuse_copy_state cs; set(&cs, 1, to);", false},
           {"struct fuse_copy_state cs; spoil(&cs, 1);", false},
           {"struct fuse_copy_state cs; some(&cs, 1);", false},
           {"struct fuse_copy_state cs; early(&cs, 1);", false},
           {"struct fuse_copy_state cs; past(&cs, 1);", false},
           {"struct fuse_copy_state cs; second(1, &cs);", false},
           {"struct fuse_copy_state cs; more(&cs, 1);", false},
           // Not on each way, or only after it is used.
           {"struct fuse_copy_state cs; if (to) fuse_copy_init(&cs, 1, to);",
            false},
           {"struct fuse_copy_state cs; if (!to) goto out;"
            " fuse_copy_init(&cs, 1, to); out:",
            false},
           {"struct fuse_copy_state cs; read(req, &cs);"
            " fuse_copy_init(&cs, 1, to);",
            false},
           // It is changed after that.
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 1, to);"
            " cs.write = 0;",
            false},
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 1, to);"
            " cs.write--;",
            false},
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 1, to);"
            " look(&cs.write);",
            false},
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 1, to);"
            " cs = kept;",
            false},
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 1, to);"
            " memset(&cs, 0, sizeof(cs));",
            false},
           // Another is used too.
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 1, to);"
            " read(req, &kept);",
            false},
           {"struct fuse_copy_state cs; fuse_copy_init(&cs, 1, to);"
            " read(req, kept.iter);",
            false},
       }) {
    EXPECT_THAT(kDev, HasSubstr(kMade));
    std::vector<std::string> rows = RowsOf(absl::StrReplaceAll(
        kDev, {{"\nint top(", kMakers}, {kMade, absl::StrCat(body, "\n")}}));
    EXPECT_EQ(absl::c_none_of(rows,
                              [&](std::string_view row) {
                                return absl::StrContains(row, kTaken);
                              }),
              shown)
        << body;
  }
}

// The length of a request with the arguments of two.
TEST(HeaderFieldsTest, ArgumentsOfTwoRequestsAreNotAddedUp) {
  std::string source = absl::StrReplaceAll(
      kDev, {{"void send_one(struct fuse_req *req)",
              "void send_one(struct fuse_req *req, struct fuse_req *next)"},
             {"sizeof(struct fuse_in_header) +",
              "sizeof(struct fuse_in_header) + "
              "fuse_len_args(next->args->in_numargs, "
              "(struct fuse_arg *) next->args->in_args) +"}});
  EXPECT_THAT(RowsOf(source),
              Contains(HasSubstr("send_one header not derived: ")));
}

TEST(HeaderFieldsTest, AStructThatIsNotAsItWasIsRefused) {
  EXPECT_THAT(RowsOf(absl::StrReplaceAll(
                  kDev, {{"struct fuse_in_arg { unsigned size;",
                          "struct fuse_in_arg { unsigned bytes;"},
                         {"in_args[1].size", "in_args[1].bytes"}})),
              Contains(HasSubstr("a request is not as it was known")));
  EXPECT_THAT(RowsOf(absl::StrReplaceAll(kDev, {{"in_args", "args_in"}})),
              Contains(HasSubstr("header not derived: ")));
  EXPECT_THAT(RowsOf("# 1 \"fs/fuse/dev.c\"\nint f(void) { return 1; }"),
              ElementsAre("k header not derived: nothing stores in one"));
}

}  // namespace
}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the fields of a request's struct may hold (argument_fields.h), of a
// small file.c with the shapes of the kernels' own, and of one change of it at
// a time.
#include "kernel/extract/argument_fields.h"

#include <array>
#include <memory>
#include <string>
#include <string_view>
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

using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;

constexpr std::string_view kFile = R"(
# 1 "fs/fuse/file.c"
typedef unsigned u32;
typedef unsigned long u64;
void *memset(void *to, int byte, u64 size);
void *kzalloc_noprof(u64 size, unsigned flags);
void *kmalloc_noprof(u64 size, unsigned flags);
void kfree(const void *p);
void look(void *p);
void take(void **p);
extern void *kept;
unsigned long copy_from_user(void *to, const void *from, u64 size);
int fuse_copy_one(void *cs, void *val, unsigned size);
struct fuse_poll_in;
void fill(struct fuse_poll_in *p);
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_args { unsigned short in_numargs; struct fuse_in_arg in_args[4]; };
struct fuse_in_header { u32 len; };
struct fuse_lock { u64 start; u32 pid; };
struct fuse_read_in { u64 fh; u32 read_flags; u32 padding; };
struct fuse_write_in { u64 fh; u32 write_flags; u32 padding; };
struct fuse_lk_in { u64 fh; struct fuse_lock lk; u32 padding; };
struct fuse_poll_in { u64 fh; u32 events; u32 flags; u32 spare[2]; };
struct fuse_rename2_in { u64 newdir; u32 flags; u32 padding; };
struct fuse_interrupt_in { u64 unique; };
struct fuse_from_daemon_in { u64 fh; };
struct fuse_req { struct fuse_in_header h; };
struct fuse_io_args { union { struct { struct fuse_read_in in; u64 ver; } read;
                              struct { struct fuse_write_in in; } write; };
                      struct fuse_args args; };
int send(struct fuse_args *args);
void lk_fill(struct fuse_args *args, struct fuse_lk_in *inarg, u64 start)
{
  memset(inarg, 0, sizeof(*inarg));
  inarg->lk.start = start;
  args->in_args[0].size = sizeof(*inarg);
  args->in_args[0].value = inarg;
}
int is_valid(u64 start) { return start != 0; }
int setlk(u64 start, int (*may)(void))
{
  struct fuse_args args = {};
  struct fuse_lk_in inarg;
  _Static_assert(sizeof(start) > 1, "a text");
  if (!is_valid(start) || !may())
    return -22;
  lk_fill(&args, &inarg, start);
  return start > sizeof(inarg.fh) ? 0 : send(&args);
}
int poll(u64 fh, int again)
{
  struct fuse_args args = {};
  struct fuse_poll_in ask = { .fh = fh };
  if (again)
    ask.flags |= 1;
  else if (fh)
    ask.flags = 4;
  asm("" : : "r"(fh));
  args.in_args[1].value = (void *)0;
  args.in_args[0].value = &ask;
  return send(&args);
}
int rename(u64 dir, u64 argsize)
{
  struct fuse_args args;
  struct fuse_rename2_in inarg;
  typeof(inarg.newdir) to = dir;
  struct fuse_lock other = { .start = dir };
  memset(&args, 0, sizeof(args));
  memset(&inarg, 0, argsize);
  inarg.newdir = to;
  args.in_numargs = argsize;
  args.in_args[1].size = args.in_args[0].size;
  args.in_args[0].size = argsize;
  args.in_args[0].value = &inarg;
  return send(&args);
}
struct fuse_io_args *io_alloc(void)
{
  struct fuse_io_args *ia = ((void *)0);
  typeof((void *)ia) got = 0;
  void *same = got;
  got = kzalloc_noprof(sizeof(*ia), 0);
  same = got;
  ia = same;
  look((void *)(ia + 1));
  return ia;
}
void done(struct fuse_args *args)
{
  struct fuse_io_args *ia = ({ void *m = (void *)args;
    ((struct fuse_io_args *)(m - __builtin_offsetof(struct fuse_io_args, args))); });
  const struct fuse_io_args *seen = ia;
  _Bool any = seen;
  if (any && ia->read.in.fh)
    kfree(ia);
}
int read(struct fuse_io_args *ia, u64 fh)
{
  ia->read.in.fh = fh;
  ia->args.in_args[0].value = &ia->read.in;
  return send(&ia->args);
}
int interrupt(void *cs)
{
  struct fuse_in_header ih = {};
  struct fuse_interrupt_in arg;
  unsigned size = sizeof(arg);
  memset(&arg, 0, sizeof(arg));
  return fuse_copy_one(cs, &ih, sizeof(ih)) || fuse_copy_one(cs, &arg, size);
}
int header(void *cs, struct fuse_req *req)
{
  return fuse_copy_one(cs, &req->h, sizeof(req->h));
}
int ioctl(const void *from)
{
  struct fuse_from_daemon_in map;
  return copy_from_user(&map, from, sizeof(map)) || map.fh;
}
int notify(void *cs)
{
  struct fuse_lock out;
  return fuse_copy_one(cs, &out, sizeof(out));
}
int write(u64 fh)
{
  struct fuse_io_args ia = {};
  ia.write.in.write_flags = 2;
  ia.args.in_args[0].value = &ia.write.in;
  return send(&ia.args);
}
)";

std::vector<std::string> RowsOf(std::string_view source,
                                const std::vector<std::string> &flags = {
                                    "-x", "c", "-std=gnu11"}) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(source, flags, "file.i");
  EXPECT_TRUE(unit.ok()) << unit.status();
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return ArgumentFieldRows("k", contexts, "");
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried. The kernels' own rows (//kernel/rows:table_check_test) show only what
// the releases so far have.
TEST(ArgumentFieldsTest, EachFieldHasWhatIsStoredInIt) {
  EXPECT_THAT(
      RowsOf(kFile),
      ElementsAre(
          "k field fuse_interrupt_in.unique is 0", "k field fuse_lk_in.fh is 0",
          "k field fuse_lk_in.lk.pid is 0",
          "k fs/fuse/file.c:lk_fill stores fuse_lk_in.lk.start as `start`",
          "k field fuse_lk_in.lk.start is 0 or stored | "
          "by=fs/fuse/file.c:lk_fill",
          "k field fuse_lk_in.padding is 0", "k field fuse_poll_in.events is 0",
          "k fs/fuse/file.c:poll stores fuse_poll_in.fh as `fh`",
          "k field fuse_poll_in.fh is 0 or stored | by=fs/fuse/file.c:poll",
          "k fs/fuse/file.c:poll stores fuse_poll_in.flags as |= `1` when "
          "`again`; or `4` when not `again` and `fh`",
          "k field fuse_poll_in.flags is 0 or stored | by=fs/fuse/file.c:poll",
          "k field fuse_poll_in.spare is 0",
          "k fs/fuse/file.c:read stores fuse_read_in.fh as `fh`",
          "k field fuse_read_in.fh is 0 or stored | by=fs/fuse/file.c:read",
          "k field fuse_read_in.padding is 0",
          "k field fuse_read_in.read_flags is 0 or stored | "
          "as=fuse_write_in.write_flags",
          "k field fuse_rename2_in.flags is 0",
          "k fs/fuse/file.c:rename stores fuse_rename2_in.newdir as `to`",
          "k field fuse_rename2_in.newdir is 0 or stored | "
          "by=fs/fuse/file.c:rename",
          "k field fuse_rename2_in.padding is 0",
          "k field fuse_write_in.fh is 0 or stored | as=fuse_read_in.fh",
          "k field fuse_write_in.padding is 0",
          "k fs/fuse/file.c:write stores fuse_write_in.write_flags as `2`",
          "k field fuse_write_in.write_flags is 0 or stored | "
          "by=fs/fuse/file.c:write"));
}

// One change of kFile, and a part of the row that it gives.
struct Change {
  std::string_view name;
  std::string_view from;
  std::string_view to;
  std::string_view row;
};

constexpr std::string_view kZeroed = "memset(inarg, 0, sizeof(*inarg));";
constexpr std::string_view kFill =
    R"(void lk_fill(struct fuse_args *args, struct fuse_lk_in *inarg, u64 start)
{
  memset(inarg, 0, sizeof(*inarg));)";
constexpr std::string_view kSized = "args.in_args[0].size = argsize;";
constexpr std::string_view kPolled = "args.in_args[0].value = &ask;\n";
constexpr std::string_view kMade = "got = kzalloc_noprof(sizeof(*ia), 0);";
constexpr std::string_view kDone = "void done(";

constexpr Change kChanges[] = {
    // A struct that does not start as 0.
    {.name = "NotZeroed",
     .from = kZeroed,
     .to = "",
     .row = "not derived: fs/fuse/file.c:setlk: `inarg` is not made 0"},
    {.name = "ZeroedLate",
     .from = kZeroed,
     .to = "inarg->fh = 1; memset(inarg, 0, sizeof(*inarg));",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "ZeroedOnOnePath",
     .from = kZeroed,
     .to = "if (start) memset(inarg, 0, sizeof(*inarg));",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "ZeroedInPart",
     .from = kZeroed,
     .to = "memset(inarg, 0, 8);",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "ZeroedToAnother",
     .from = kZeroed,
     .to = "memset(inarg, 1, sizeof(*inarg));",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "MoreSentThanZeroed",
     .from = kSized,
     .to = "",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "ZeroedAsMuchAsAnotherSends",
     .from = kSized,
     .to = "args.in_args[0].size = sizeof(inarg); "
           "args.in_args[2].size = argsize;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "MoreSentThanZeroedAfterAll",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; args.in_args[0].size += 8;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "MoreSentThanZeroedByAPointer",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; "
           "struct fuse_in_arg *first = args.in_args; first->size = 64;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SentInTwoArguments",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; args.in_args[2].size = 16; "
           "args.in_args[2].value = &inarg;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SentByAnotherName",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; args.in_args[2].size = 16; "
           "struct fuse_rename2_in *same = &inarg; "
           "args.in_args[2].value = same;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "AnArgumentAssigned",
     .from = "return send(&args);\n}\nstruct fuse_io_args *io_alloc",
     .to = "args.in_args[0] = args.in_args[3]; return send(&args);\n}\n"
           "struct fuse_io_args *io_alloc",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SizedByAPointerWithANumber",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; struct fuse_in_arg *first = "
           "args.in_args; first[0].size = 64;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SizedByAPointerToTheRequest",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; (&args)->in_args[0].size = 64;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SizedByAVariableNumber",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; args.in_args[dir].size = 64;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SizedInAnArrayOfRequests",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; struct fuse_args all[2]; "
           "all[0].in_args[0].size = 64;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "TheAddressOfTheSizeGiven",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; look(&args.in_args[0].size);",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SizedAtFirst",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; struct fuse_in_arg one = {64, 0};",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "ARequestAssigned",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; args = *(struct fuse_args *)kept;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "SentByAPointerThatIsKept",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; struct fuse_rename2_in *same; same "
           "= &inarg;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "APointerZeroedByASize",
     .from = kZeroed,
     .to = "memset(inarg, 0, start);",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "ZeroedInPartAndGivenAway",
     .from = kSized,
     .to = "args.in_args[0].size = argsize; look(&inarg);",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "AnotherSizeSent",
     .from = "memset(&inarg, 0, argsize);",
     .to = "memset(&inarg, 0, argsize); argsize += 8;",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "JumpedPast",
     .from = "struct fuse_poll_in ask = { .fh = fh };",
     .to = "if (fh) goto past; struct fuse_poll_in ask = { .fh = fh }; "
           "past:",
     .row = ":poll: `ask` is not made 0 first"},
    {.name = "Copied",
     .from = "struct fuse_poll_in ask = { .fh = fh };",
     .to = "struct fuse_poll_in from = {}; struct fuse_poll_in ask = "
           "from;",
     .row = ":poll: a struct starts as `from`"},
    {.name = "SmallMemberFirst",
     .from = "union {",
     .to = "union { u32 small;",
     .row = ":write: fuse_read_in.fh may not be 0 at first, in a union"},
    {.name = "StartsWithAValue",
     .from = "struct fuse_io_args ia = {};",
     .to = "struct fuse_io_args ia = { .write = { .in = { .fh = 7 } } };",
     .row = "stores fuse_write_in.fh as `7`"},
    {.name = "NotZeroedMemory",
     .from = kMade,
     .to = "got = kmalloc_noprof(sizeof(*ia), 0);",
     .row = ":io_alloc: a struct may be made, not as 0, by "
            "`kmalloc_noprof(sizeof(*ia), 0)`"},
    {.name = "MadeElsewhere",
     .from = kMade,
     .to = "got = kept;",
     .row = ":io_alloc: a struct may be made, not as 0, by `kept`"},
    {.name = "MadeThroughAnAddress",
     .from = kMade,
     .to = "take(&got);",
     .row = ":io_alloc: a struct may be made, not as 0, by `got`"},
    {.name = "MadeOfNothing",
     .from = "void *same = got;\n  got = kzalloc_noprof(sizeof(*ia), 0);\n"
             "  same = got;",
     .to = "void *same;",
     .row = ":io_alloc: a struct may be made, not as 0, by `same`"},
    {.name = "MadeAndMoved",
     .from = kMade,
     .to = "got = kzalloc_noprof(sizeof(*ia), 0); got += 8;",
     .row = ":io_alloc: a struct may be made, not as 0, by `got`"},
    {.name = "MadeAndMovedByOne",
     .from = kMade,
     .to = "got = kzalloc_noprof(sizeof(*ia), 0); got++;",
     .row = ":io_alloc: a struct may be made, not as 0, by `got`"},
    {.name = "MadeByAssembly",
     .from = kMade,
     .to = R"(asm("" : "=r"(got));)",
     .row = ":io_alloc: a struct may be made, not as 0, by `got`"},
    {.name = "MadeInTheMiddle",
     .from = kMade,
     .to = "got = kept + 8;",
     .row = ":io_alloc: a struct may be made, not as 0, by `kept + 8`"},
    {.name = "MadeOfANumber",
     .from = "ia = same;",
     .to = "ia = (struct fuse_io_args *)4096ul;",
     .row = ":io_alloc: a struct may be made, not as 0, by `4096ul`"},
    {.name = "MadeByTheCaller",
     .from = kDone,
     .to = "u64 made(void *p) { return ((struct fuse_lk_in *)p)->fh; } "
           "void done(",
     .row = ":made: a struct may be made, not as 0, by `p`"},
    {.name = "ZeroedTooDeep",
     .from = kFill,
     .to = "void last(struct fuse_lk_in *p) { memset(p, 0, sizeof(*p)); } "
           "void next(struct fuse_lk_in *p) { last(p); } "
           "void lk_fill(struct fuse_args *args, struct fuse_lk_in *inarg, "
           "u64 start) { next(inarg);",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "ReturnsBeforeItIsZeroed",
     .from = kZeroed,
     .to = "if (!start) return; memset(inarg, 0, sizeof(*inarg));",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "ReturnsBeforeTheCallThatZeroes",
     .from = kFill,
     .to = "void last(struct fuse_lk_in *p) { memset(p, 0, sizeof(*p)); } "
           "void lk_fill(struct fuse_args *args, struct fuse_lk_in *inarg, "
           "u64 start) { if (!start) return; last(inarg);",
     .row = ":setlk: `inarg` is not made 0 first"},
    {.name = "UsedInNoBlock",
     .from = "memset(&inarg, 0, argsize);",
     .to = "switch (dir) { case sizeof(inarg.newdir): return 0; } "
           "memset(&inarg, 0, argsize);",
     .row = ":rename: `inarg` is not made 0 first"},
    {.name = "NoneIsSent",
     .from = kFile,
     .to = "\n# 1 \"fs/fuse/file.c\"\nint f(void) { return 0; }\n",
     .row = "k field not derived: none is sent"},
    // Memory that is not 0, and a struct that is no part of one that was made.
    {.name = "LessThanIsMade",
     .from = kMade,
     .to = "got = (char *)kmalloc_noprof(sizeof(*ia), 0) - 0;",
     .row = ":io_alloc: a struct may be made, not as 0, by"},
    {.name = "LessInABlock",
     .from = "ia = same;",
     .to = "ia = ({ void *m = (char *)same + 8; "
           "(struct fuse_io_args *)(m - 8); });",
     .row = ":io_alloc: a struct may be made, not as 0, by `m - 8`"},
    // What is sent in another way than by `value = &STRUCT`.
    {.name = "SentAtFirst",
     .from = kDone,
     .to = "int more(void) { struct fuse_rename2_in in; struct fuse_args args ="
           " {.in_args = {{.value = &in}}}; return send(&args); } void done(",
     .row = ":more: `in` is not made 0 first"},
    {.name = "OneThatNoOtherSends",
     .from = kDone,
     .to = "struct fuse_more_in { u64 fh; }; int more(void) {"
           " struct fuse_more_in in; struct fuse_args args ="
           " {.in_args = {{.value = &in}}}; return send(&args); } void done(",
     .row = ":more: `in` is not made 0 first"},
    {.name = "SentAsAnother",
     .from = kDone,
     .to = "struct fuse_more_in { u64 fh; }; int more(void) {"
           " struct fuse_more_in in; struct fuse_args args = {};"
           " void *at = &in; args.in_args[0].value = at;"
           " return send(&args); } void done(",
     .row = ":more: `in` is not made 0 first"},
    // What is sent from a pointer that does not say what it points to.
    {.name = "SentFromACall",
     .from = kDone,
     .to = "void *pick(void); int more(void) {"
           " struct fuse_args args = {}; void *at = pick();"
           " args.in_args[0].value = at;"
           " return send(&args); } void done(",
     .row = ":more: it is not known what is sent from `pick()`"},
    {.name = "SentFromAField",
     .from = kDone,
     .to = "struct kept { void *buf; }; int more(struct kept *k) {"
           " struct fuse_args args = {}; args.in_args[0].value = k->buf;"
           " return send(&args); } void done(",
     .row = ":more: it is not known what is sent from `k->buf`"},
    {.name = "SentFromWhatIsSetByItsAddress",
     .from = kDone,
     .to = "int more(void) {"
           " struct fuse_args args = {}; void *at = 0; take(&at);"
           " args.in_args[0].value = at;"
           " return send(&args); } void done(",
     .row = ":more: it is not known what is sent from `at`"},
    {.name = "SentFromANumber",
     .from = kDone,
     .to = "int more(u64 *n) {"
           " struct fuse_args args = {}; args.in_args[0].value = (void *)n[1];"
           " return send(&args); } void done(",
     .row = ":more: it is not known what is sent from `n[1]`"},
    {.name = "SentFromNewMemory",
     .from = kDone,
     .to = "int more(void) {"
           " struct fuse_args args = {}; void *at = kzalloc_noprof(8, 0);"
           " args.in_args[0].value = at;"
           " return send(&args); } void done(",
     .row = ":more: it is not known what is sent from `at`"},
    {.name = "WhatIsSentIsRead",
     .from = kPolled,
     .to = "ask.events = args.in_args[0].value != 0;\n"
           "args.in_args[0].value = &ask;\n",
     .row = ":poll stores fuse_poll_in.events as "
            "`args.in_args[0].value != 0`"},
    {.name = "SentByAPointer",
     .from = kPolled,
     .to = "const void **to = &args.in_args[0].value; *to = &ask;\n",
     .row = ":poll: what is sent is said by `&args.in_args[0].value`"},
    {.name = "AtFileScope",
     .from = "int send(",
     .to = "struct fuse_lk_in of_all; int send(",
     .row = "`of_all` is a struct at file scope"},
    // One that something else may write.
    {.name = "WrittenOver",
     .from = kPolled,
     .to = "look(&ask); args.in_args[0].value = &ask;\n",
     .row = ":poll: an address is given to `look(&ask)`"},
    {.name = "AnotherStructIsSent",
     .from = kPolled,
     .to = "struct fuse_lock one = {}; args.in_args[0].value = &one;\n",
     .row = "k field fuse_lock is sent and has no rows | "
            "by=fs/fuse/file.c:poll"},
    {.name = "GivenAway",
     .from = kPolled,
     .to = "args.in_args[0].value = &ask; fill(&ask);\n",
     .row = ":poll: an address is given to `fill(&ask)`"},
    {.name = "WrittenByTheServer",
     .from = kPolled,
     .to = "args.in_args[0].value = &ask; fuse_copy_one(0, &ask, 8);\n",
     .row = ":poll: an address is given to `fuse_copy_one(0, &ask, 8)`"},
    {.name = "PointerGivenAway",
     .from = "return ia;",
     .to = "look(&ia); return ia;",
     .row = ":io_alloc: an address is given to `look(&ia)`"},
    {.name = "Counted",
     .from = "ask.flags = 4;",
     .to = "ask.flags++;",
     .row = ":poll: a field is used as `ask.flags++`"},
    {.name = "AddressOfAField",
     .from = kPolled,
     .to = "look(&ask.flags); args.in_args[0].value = &ask;\n",
     .row = ":poll: a field is used as `&ask.flags`"},
    {.name = "Assigned",
     .from = kPolled,
     .to = "ask = (struct fuse_poll_in){}; args.in_args[0].value = "
           "&ask;\n",
     .row = ":poll: a struct is used as `ask = (struct fuse_poll_in){}`"},
    {.name = "PastItsEnd",
     .from = kPolled,
     .to = "args.in_args[0].value = &ask + 2;\n",
     .row = ":poll: an address is computed as `&ask + 2`"},
    {.name = "BeforeIt",
     .from = kPolled,
     .to = "args.in_args[0].value = &ask - 1;\n",
     .row = ":poll: an address is computed as `&ask - 1`"},
    {.name = "ReturnedAsAnother",
     .from = kDone,
     .to = "void *lost(struct fuse_io_args *ia) { return ia; } void done(",
     .row = ":lost: an address is given to `return ia`"},
    {.name = "PartAssigned",
     .from = "inarg->lk.start = start;",
     .to = "inarg->lk = (struct fuse_lock){};",
     .row = ":lk_fill: a field is used as `inarg->lk = (struct fuse_lock){}`"},
    {.name = "InAnArray",
     .from = "ask.flags = 4;",
     .to = "ask.spare[0] = 4;",
     .row = ":poll: a field is used as `ask.spare`"},
    {.name = "ByAssembly",
     .from = kPolled,
     .to = "asm(\"\" : \"=m\"(ask)); args.in_args[0].value = &ask;\n",
     .row = ":poll: assembly is given a struct in"},
    {.name = "AddressToAssembly",
     .from = kPolled,
     .to = "asm(\"\" : : \"r\"(&ask)); args.in_args[0].value = &ask;\n",
     .row = ":poll: assembly is given a struct in"},
    {.name = "SharedWithAnother",
     .from = "struct { struct fuse_write_in in; } write;",
     .to = "struct { struct fuse_write_in in; } write; u64 other;",
     .row = "not derived: fuse_read_in.fh shares its bytes in a union"},
    // And what a row says of a store.
    {.name = "JumpedTo",
     .from = "if (again)\n    ask.flags |= 1;",
     .to = "if (fh > 9) goto in; if (again) { in: ask.flags |= 1; }",
     .row = "fuse_poll_in.flags as |= `1`; or"},
    {.name = "InACondition",
     .from = "if (again)",
     .to = "if ((ask.events = 4))",
     .row = "stores fuse_poll_in.events as `4`"},
    {.name = "InTwoFunctions",
     .from = "return ia;",
     .to = "ia->read.in.fh = 9; return ia;",
     .row = "k field fuse_read_in.fh is 0 or stored | "
            "by=fs/fuse/file.c:io_alloc, fs/fuse/file.c:read"},
};

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ArgumentFieldsTest, AChangeGivesTheRow) {
  std::vector<std::string> rows = RowsOf(kFile);
  for (const Change &change : kChanges) {
    SCOPED_TRACE(change.name);
    ASSERT_THAT(kFile, HasSubstr(change.from));
    EXPECT_THAT(rows, Not(Contains(HasSubstr(change.row))));
    EXPECT_THAT(RowsOf(absl::StrReplaceAll(kFile, {{change.from, change.to}})),
                Contains(HasSubstr(change.row)));
  }
}

// What row_gaps.txt names, and a pointer that is to no struct.
//
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ArgumentFieldsTest, WhatIsLeftOrIsNoStructMovesNoRow) {
  constexpr std::array<std::string_view, 7> kLeft = {
      "args.in_args[0].value = given;",
      "void *at = given; args.in_args[0].value = at;",
      "args.in_args[0].value = krealloc_noprof(given, 8, 0);",
      "args.in_args[0].value = (void *)fuse_get_user_addr(given);",
      "char *at = name(); args.in_args[0].value = at;",
      "args.in_args[0].value = name();",
      "void *none = name(); args.in_args[0].value = none;",
  };
  std::vector<std::string> rows = RowsOf(kFile);
  for (std::string_view left : kLeft) {
    SCOPED_TRACE(left);
    std::string more = absl::StrCat(
        "char *name(void); u64 fuse_get_user_addr(void *of);"
        " void *krealloc_noprof(void *p, u64 size, unsigned flags);"
        " int more(void *given) { struct fuse_args args = {}; ",
        left, " return send(&args); } ", kDone);
    EXPECT_EQ(RowsOf(absl::StrReplaceAll(kFile, {{kDone, more}})), rows);
  }
}

// Clang builds no CFG of a function with a __finally, which a target of Windows
// has alone (kinds_test.cc), and so nobody knows what is run first.
//
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(ArgumentFieldsTest, AFunctionWithNoCfgHasNoFirstUse) {
  EXPECT_THAT(
      RowsOf(absl::StrReplaceAll(kFile, {{kPolled,
                                          "args.in_args[0].value = &ask;\n"
                                          "__try { } __finally { }\n"}}),
             {"-x", "c", "-std=gnu11", "--target=x86_64-pc-windows-msvc",
              "-fms-extensions"}),
      Contains(HasSubstr(":poll: `ask` is not made 0 first")));
}

}  // namespace
}  // namespace dcfs

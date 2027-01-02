// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The claims that are written of rows (claims.h), on the kernel's own patterns
// (acl.c, dir.c, iomode.c), and what has none.
//
// No proof: what the writer makes of C has no model to prove against. None
// tried. Each claim is for a proof of its row.
#include "kernel/extract/claims.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/replies.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::EndsWith;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Pair;
using ::testing::StartsWith;

constexpr std::string_view kKernel = R"(
# 1 "include/uapi/linux/fuse.h"
struct fuse_entry_out { unsigned long nodeid; unsigned mode, size; };
struct fuse_name_out { char name[13]; };
# 1 "include/linux/kernel.h"
#define NULL ((void *)0)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define BUG_ON(x) do { if (unlikely(x)) do { stop(); } while (0); } while (0)
#define IS_DIR(m) (((m) & 7) == 4)
#define MODE_OF_O() (o->mode)
#define AND_LESS(a, b) ((void)0, (a) < (b))
#define ONCE(x) ({ do { if (sizeof(x) > 8) too_big(); } while (0); \
  *(const volatile typeof(x) *)&(x); })
struct inode { int mode; };
struct file { struct inode *inode; };
extern int known;
void too_big(void) __attribute__((error("too big")));
void stop(void);
void lock(struct inode *inode);
int raw(void);
void fuse_make_bad(struct inode *inode);
struct state;
int fuse_copy_one(struct state *cs, void *val, unsigned size) {
  return cs ? 0 : -14;
}
void fuse_copy_finish(struct state *cs);
struct inode *fuse_ilookup(struct file *file, unsigned long nodeid, int **fm);
static inline struct inode *file_inode(struct file *file) {
  return file->inode;
}
static inline int once(struct fuse_entry_out *o) { return ONCE(o->mode); }
static inline int halved(int n) { n = n / 2; return n; }
static inline int barred(int n) { asm(""); return n; }
static inline int counted(int n) { while (n > 9) n -= 9; return n; }
static inline int forever(int n) { do { if (n) return 1; } while (1); }
# 1 "fs/fuse/dir.c"
)";

// The claims of the rows of `code`.
absl::StatusOr<Claims> AllClaimsIn(std::string_view code) {
  ASSIGN_OR_RETURN(
      std::unique_ptr<clang::ASTUnit> unit,
      ParseUnit(absl::StrCat(kKernel, code), {"-std=gnu11"}, "fs/fuse/dir.c",
                llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>()));
  // Each of two units has the code, as that of a header.
  std::vector<clang::ASTContext *> contexts(2, &unit->getASTContext());
  ASSIGN_OR_RETURN(Replies replies, ReplyRows("k", contexts, "", {}, {}, {}));
  return std::move(replies.claims);
}

// The line about each, with the claim that it is of.
absl::StatusOr<std::vector<std::string>> ClaimsIn(std::string_view code) {
  ASSIGN_OR_RETURN(Claims claims, AllClaimsIn(code));
  std::vector<std::string> lines = std::move(claims.list);
  for (std::string &line : lines) {
    std::vector<std::string_view> words = absl::StrSplit(line, ' ');
    if (words[0] == "no") {
      continue;
    }
    std::string begins = absl::StrCat("bool ", words[2], "(");
    for (std::string_view one :
         absl::StrSplit(claims.files[std::string(words[1])], '\n')) {
      if (absl::StartsWith(one, begins)) {
        absl::StrAppend(&line, " | ", one);
        break;
      }
    }
  }
  return lines;
}

// The same of `int f(...)` with `body`, but the wrong ones.
absl::StatusOr<std::vector<std::string>> ClaimsOfBody(std::string_view body) {
  ASSIGN_OR_RETURN(
      std::vector<std::string> claims,
      ClaimsIn(absl::StrCat("int f(struct fuse_entry_out *o, struct file *file,"
                            " int n) { ",
                            body, " }")));
  std::erase_if(claims, [](std::string_view line) {
    return absl::StartsWith(line, "wrong ");
  });
  return claims;
}

// A claim of `f` by `n` that holds where `condition` does.
std::string Claim(std::string_view name, std::string_view condition,
                  std::string_view answer, std::string_view given = "nothing",
                  std::string_view loops = "none") {
  std::string head = absl::StrCat(
      "bool ", name,
      "(struct fuse_entry_out *my_o, struct file *my_file, int my_n)");
  return absl::StrCat(
      "claim fs/fuse/dir.c ", name, " | given ", given, " | loops ", loops,
      " | ", head, "; ", head, " { return !(", condition,
      ") || ({ long got = (long)f(my_o, my_file, my_n); ", answer, "; }); }");
}

TEST(ClaimsTest, ASideThatReturnsANumberIsAClaimWithTwoWrongOnes) {
  EXPECT_THAT(ClaimsIn("static int f(struct fuse_entry_out *o) {"
                       " if (o->nodeid > 1) return -5; return raw(); }"),
              IsOkAndHolds(ElementsAre(
                  "claim fs/fuse/dir.c f_1_then | given nothing | loops none | "
                  "bool f_1_then(struct fuse_entry_out *my_o); "
                  "bool f_1_then(struct fuse_entry_out *my_o) { return "
                  "!((my_o->nodeid > 1)) || ({ long got = (long)f(my_o); got "
                  "== -5; }); }",
                  "wrong fs/fuse/dir.c f_1_then_answer | "
                  "bool f_1_then_answer(struct fuse_entry_out *my_o); "
                  "bool f_1_then_answer(struct fuse_entry_out *my_o) { return "
                  "!((my_o->nodeid > 1)) || !({ long got = (long)f(my_o); got "
                  "== -5; }); }",
                  "wrong fs/fuse/dir.c f_1_then_turned | "
                  "bool f_1_then_turned(struct fuse_entry_out *my_o); "
                  "bool f_1_then_turned(struct fuse_entry_out *my_o) { return "
                  "!(!(my_o->nodeid > 1)) || ({ long got = (long)f(my_o); got "
                  "== -5; }); }")));
}

TEST(ClaimsTest, TheClaimsOfASourceAreAFileThatIncludesIt) {
  EXPECT_THAT(
      AllClaimsIn("static _Bool f(struct fuse_entry_out *o) {"
                  " return o->nodeid > 1; }"),
      IsOkAndHolds(Field(
          &Claims::files,
          ElementsAre(
              Pair("fs/fuse/dir.c",
                   AllOf(StartsWith("// SPDX-License-Identifier: GPL-2.0-only\n"
                                    "#include \"dir.c\"\n"
                                    "bool f_1_holds("),
                         HasSubstr("; }\nbool f_1_holds_answer("),
                         EndsWith("; }\n")))))));
}

TEST(ClaimsTest, APredicateIsAClaim) {
  EXPECT_THAT(
      ClaimsIn("static _Bool f(struct fuse_entry_out *o) {"
               " return o->nodeid > 1; }"),
      IsOkAndHolds(ElementsAre(
          "claim fs/fuse/dir.c f_1_holds | given nothing | loops none | "
          "bool f_1_holds(struct fuse_entry_out *my_o); "
          "bool f_1_holds(struct fuse_entry_out *my_o) { return "
          "({ long got = (long)f(my_o); got == !!(my_o->nodeid > 1); }); }",
          "wrong fs/fuse/dir.c f_1_holds_answer | "
          "bool f_1_holds_answer(struct fuse_entry_out *my_o); "
          "bool f_1_holds_answer(struct fuse_entry_out *my_o) { return "
          "!({ long got = (long)f(my_o); got == !!(my_o->nodeid > 1); }); }")));
}

TEST(ClaimsTest, WhatIsBeforeTheConditionIsSaidByTheEntry) {
  struct Case {
    std::string_view before;
    std::string_view asks = "o->nodeid > 1";
    std::string_view condition;
    std::string_view given = "nothing";
  };
  constexpr Case kCases[] = {
      {.before = "int m = n + 1, unused; ;",
       .asks = "o->nodeid > m",
       .condition = "(my_o->nodeid > ((int)(my_n + 1)))"},
      {.before = "struct inode *i = file_inode(file);",
       .asks = "i->mode && /* a\n comment */\no->mode",
       .condition =
           "(((struct inode *)(file_inode(my_file)))->mode && my_o->mode)"},
      {.before = "struct fuse_entry_out *e, all[2];",
       .asks = "o->nodeid > sizeof(*e) + sizeof(all) + sizeof(*o) + "
               "sizeof(int)",
       .condition = "(my_o->nodeid > sizeof(*(*(struct fuse_entry_out **)0)) + "
                    "sizeof((*(struct fuse_entry_out (*)[2])0)) + "
                    "sizeof(*my_o) + sizeof(int))"},
      {.before = "if (n) return 3; if (n > 1) { raw(); return 4; }",
       .condition = "!(my_n) && !(my_n > 1) && (my_o->nodeid > 1)"},
      {.before = "if (n) goto out; else if (n > 1) return 4; else n + 1;",
       .condition =
           "!(my_n) && !(!(my_n) && (my_n > 1)) && (my_o->nodeid > 1)"},
      {.before = "if (n) {} else goto out;",
       .condition = "!(!(my_n)) && (my_o->nodeid > 1)"},
      {.before = "if (sizeof(int) == 4) n + 1; struct fuse_entry_out e = {0};",
       .condition = "(my_o->nodeid > 1)"},
      {.before = "if (n) { int m = n; if (m > 2) return 3; } else { if (n + 1) "
                 "return 4; }",
       .condition = "!((my_n) && (((int)(my_n)) > 2)) && "
                    "!(!(my_n) && (my_n + 1)) && (my_o->nodeid > 1)"},
      {.before = "if (sizeof(int) == 1) raw();",
       .condition = "(my_o->nodeid > 1)"},
      {.before = "BUG_ON(n > 1);",
       .condition = "!(my_n > 1) && (my_o->nodeid > 1)",
       .given = "!(my_n > 1)"},
      {.before = "int m; m = n; m += 1; n = 3;",
       .asks = "o->nodeid > m",
       .condition = "(my_o->nodeid > ((int)(((int)(my_n)) + (1))))"},
      {.before = "int m; if (n) m = 2;", .condition = "(my_o->nodeid > 1)"},
      {.before = "if (({ int k = n; k += 1; k; })) return 1;",
       .condition = "!(({ int k = my_n; k += 1; k; })) && (my_o->nodeid > 1)"},
      {.before = "",
       .asks = "IS_DIR(o->mode) && halved((typeof(n))o->mode) "
               "&& halved(1)",
       .condition = "(IS_DIR(my_o->mode) && "
                    "halved((typeof(my_n))my_o->mode) && halved(1))"}};
  for (const Case &one : kCases) {
    EXPECT_THAT(ClaimsOfBody(absl::StrCat(one.before, " if (", one.asks,
                                          ") return -5; out: return raw();")),
                IsOkAndHolds(ElementsAre(
                    Claim("f_1_then", one.condition, "got == -5", one.given))))
        << one.before << one.asks;
  }
}

// Who comes to a label by a `goto` is asked by no condition between the two.
// No proof: what the writer makes of C has no model to prove against. None
// tried.
TEST(ClaimsTest, NothingIsSaidBehindALabel) {
  for (std::string_view label : {"skip: ;", "if (n > 2) { skip: n + 1; }"}) {
    EXPECT_THAT(ClaimsOfBody(absl::StrCat(
                    "if (n) goto skip; if (n > 1) return 3; ", label,
                    " if (o->nodeid) return -5; return raw();")),
                IsOkAndHolds(AllOf(
                    Not(IsEmpty()),
                    Each(EndsWith(" | before it, a goto may come to skip")))))
        << label;
  }
}

// What the daemon wrote, and the inode that it names, is a variable of the
// claims' own. What a proof takes for granted for it is said.
TEST(ClaimsTest, WhatACopyBringsAndALookupFindsHasAStandIn) {
  ASSERT_OK_AND_ASSIGN(Claims claims, AllClaimsIn(R"(
static int f(struct file *file, unsigned size, struct state *cs) {
  struct fuse_entry_out out;
  struct inode *inode;
  int err = -5;
  if (size < sizeof(out)) goto err;
  err = fuse_copy_one(cs, &out, sizeof(out));
  if (err) goto err;
  fuse_copy_finish(cs);
  size -= sizeof(out);
  if (size != out.size) return -22;
  inode = fuse_ilookup(file, out.nodeid, NULL);
  if (!inode) return -2;
err:
  return err;
})"));
  EXPECT_THAT(
      claims.list,
      AllOf(Contains("claim fs/fuse/dir.c f_1_then | given nothing | loops none"
                     " | trusts fuse_copy_finish, fuse_copy_one f_gives"
                     " | requires f_1_then_apart"),
            Contains("claim fs/fuse/dir.c f_2_then | given nothing | loops none"
                     " | trusts fuse_copy_finish, fuse_copy_one f_gives, "
                     "fuse_ilookup claims_finds | requires f_2_then_apart")));
  constexpr std::string_view kParameters =
      "(struct file *my_file, unsigned int my_size, struct state *my_cs)";
  constexpr std::string_view kCall =
      " || ({ long got = (long)f(my_file, my_size, my_cs); got == ";
  std::string before =
      "{ return !(!(my_size < sizeof((*(struct fuse_entry_out *)0))) && "
      "!(((int)(claims_copied))) && ";
  std::string differs =
      "(((unsigned int)(my_size - (sizeof((*(struct fuse_entry_out *)0))))) "
      "!= f_said.size)";
  auto apart = [](std::string_view global) {
    return absl::StrCat("(unsigned long)my_file - (unsigned long)&", global,
                        " >= sizeof(", global, ") && (unsigned long)&", global,
                        " - (unsigned long)my_file >= sizeof(*my_file)");
  };
  // A line for each, and once for the rows that have it.
  std::vector<std::string> lines =
      absl::StrSplit(claims.files["fs/fuse/dir.c"], '\n');
  EXPECT_THAT(
      lines,
      AllOf(
          Contains("extern const int claims_copied;").Times(1),
          Contains("extern const struct fuse_entry_out f_said;").Times(1),
          Contains(EndsWith("bool f_gives(struct state *a0, void *a1, unsigned "
                            "int a2, int got) { return got == claims_copied && "
                            "(got || a2 != sizeof(f_said) || ("
                            "((unsigned long long *)a1)[0] == "
                            "((const unsigned long long *)&f_said)[0] && "
                            "((unsigned long long *)a1)[1] == "
                            "((const unsigned long long *)&f_said)[1])); }"))
              .Times(1),
          Contains("extern struct inode claims_inode;").Times(1),
          Contains("extern const unsigned int claims_is_found;").Times(1),
          Contains(EndsWith("bool claims_finds(struct file *a0, unsigned "
                            "long a1, int **a2, struct inode *got) { return "
                            "got == (claims_is_found ? &claims_inode : 0); "
                            "}"))
              .Times(1)));
  EXPECT_THAT(
      lines,
      AllOf(
          Contains(EndsWith(absl::StrCat("bool f_1_then_apart", kParameters,
                                         " { return ", apart("claims_copied"),
                                         " && ", apart("f_said"), "; }"))),
          Contains(EndsWith(absl::StrCat(
              "bool f_2_then_apart", kParameters,
              " { return (unsigned long)&claims_inode > 4095 && ",
              apart("claims_copied"), " && ", apart("f_said"), " && ",
              apart("claims_inode"), " && ", apart("claims_is_found"), "; }"))),
          Contains(
              EndsWith(absl::StrCat("bool f_1_then", kParameters, " ", before,
                                    differs, ")", kCall, "-22; }); }"))),
          Contains(EndsWith(absl::StrCat(
              "bool f_2_then", kParameters, " ", before, "!", differs,
              " && (!((struct inode *)((claims_is_found ? &claims_inode : "
              "0)))))",
              kCall, "-2; }); }")))));
}

// A call may change what a pointer leads to. So a field that is read after one
// is a constant of the claims too, which the last call before it gives a name.
TEST(ClaimsTest, AFieldThatIsReadAfterACallHasAStandIn) {
  ASSERT_OK_AND_ASSIGN(Claims claims, AllClaimsIn(R"(
struct flags { unsigned is_set : 1; _Bool is_new; struct { int deep; } in; };
static int f(struct inode *dir, struct flags *flags, struct state *cs) {
  struct fuse_entry_out out;
  struct inode *inode;
  int was = dir->mode;
  int err = fuse_copy_one(cs, &out, sizeof(out));
  if (err) return err;
  if (dir->mode && out.size) return -5;
  inode = fuse_ilookup(NULL, out.nodeid, NULL);
  if (!inode) return -2;
  if (IS_DIR(inode->mode) && out.mode && was + dir->mode) return -22;
  if (flags->is_set && flags->is_new && (flags)->in.deep && !flags->is_set &&
      out.mode)
    return -7;
  return raw();
})"));
  constexpr std::string_view kMine =
      ", struct inode *my_dir, struct flags *my_flags, struct state *my_cs)";
  constexpr std::string_view kFound =
      "((struct inode *)((claims_is_found ? &claims_inode : 0)))";
  std::vector<std::string> lines =
      absl::StrSplit(claims.files["fs/fuse/dir.c"], '\n');
  EXPECT_THAT(
      lines,
      AllOf(Contains("extern const int f_reads_mode;").Times(1),
            Contains("extern const int f_reads_mode_2;").Times(1),
            Contains("extern const int f_reads_mode_3;").Times(1),
            Contains("extern const unsigned int f_reads_is_set;").Times(1),
            // Not a bool: the byte of one may be another than 0 and 1.
            Contains("extern const unsigned int f_reads_is_new;").Times(1),
            Contains("extern const int f_reads_deep;").Times(1)));
  EXPECT_THAT(
      lines,
      AllOf(Contains(AllOf(HasSubstr("return !(!(((int)(claims_copied))) && "
                                     "(f_reads_mode && f_said.size)) || "),
                           HasSubstr("got == -5"))),
            Contains(
                AllOf(HasSubstr(" && !(f_reads_mode && f_said.size) && "),
                      HasSubstr("(IS_DIR(f_reads_mode_2) && f_said.mode && "
                                "((int)(my_dir->mode)) + f_reads_mode_3)) || "),
                      HasSubstr("got == -22"))),
            Contains(AllOf(HasSubstr("(f_reads_is_set && f_reads_is_new && "
                                     "f_reads_deep && !f_reads_is_set &&"),
                           HasSubstr("got == -7")))));
  // Each claim has what the calls before its condition give names to.
  EXPECT_THAT(
      lines, AllOf(Contains(AllOf(
                       HasSubstr(absl::StrCat(" int got", kMine, " { return ")),
                       StartsWith("bool f_1_then_gives("),
                       EndsWith(" && my_dir->mode == f_reads_mode; }"))),
                   Contains(AllOf(HasSubstr(absl::StrCat(" struct inode *got",
                                                         kMine, " { return ")),
                                  StartsWith("bool f_3_then_finds("),
                                  EndsWith(absl::StrCat(
                                      "(!claims_is_found || ", kFound,
                                      "->mode == f_reads_mode_2) && "
                                      "my_dir->mode == f_reads_mode_3; }")))),
                   Contains(AllOf(StartsWith("bool f_2_then_gives("),
                                  EndsWith("my_dir->mode == f_reads_mode; }"))),
                   Contains(StartsWith("bool claims_finds(")).Times(1)));
  EXPECT_THAT(claims.list,
              AllOf(Contains(EndsWith(" | trusts fuse_copy_one f_1_then_gives"
                                      " | requires f_1_then_apart"))
                        .Times(2),
                    Contains(EndsWith(" | trusts fuse_copy_one f_2_then_gives, "
                                      "fuse_ilookup claims_finds"
                                      " | requires f_2_then_apart")),
                    Contains(EndsWith(" | trusts fuse_copy_one f_3_then_gives, "
                                      "fuse_ilookup f_3_then_finds"
                                      " | requires f_3_then_apart"))));
}

// A proof goes on behind the condition, to what stands for the calls there.
TEST(ClaimsTest, WhatIsCalledBehindTheConditionHasAStandIn) {
  ASSERT_OK_AND_ASSIGN(Claims claims, AllClaimsIn(R"(
static int f(struct fuse_entry_out *o, struct state *cs) {
  struct fuse_name_out out;
  int err = -5;
  if (o->nodeid) goto err;
  err = fuse_copy_one(cs, &out, sizeof(out));
  if (err) return err;
  raw();
err:
  fuse_copy_finish(cs);
  return err;
})"));
  EXPECT_THAT(
      claims.list,
      ElementsAre("claim fs/fuse/dir.c f_1_then | given nothing | loops none"
                  " | trusts fuse_copy_finish",
                  "wrong fs/fuse/dir.c f_1_then_answer"
                  " | trusts fuse_copy_finish",
                  "wrong fs/fuse/dir.c f_1_then_turned"
                  " | trusts fuse_copy_finish, fuse_copy_one f_gives"
                  " | requires f_1_then_turned_apart"));
}

// What is taken for granted of a function is of each call that it has: of one
// that a stand-in is not for, that would be false.
TEST(ClaimsTest, AnotherCallOfWhatIsTrustedHasNoClaim) {
  struct Case {
    std::string_view behind;
    std::string_view why;
  };
  constexpr Case kCases[] = {
      {.behind = "if (fuse_copy_one(cs, &out, sizeof(out))) return -7;",
       .why = "behind it, `fuse_copy_one(cs, &out, sizeof(out))` copies once "
              "more"},
      {.behind = "if (fuse_copy_one(cs, o, 4)) return -7;",
       .why = "behind it, `fuse_copy_one(cs, o, 4)` copies what is no "
              "variable"},
      {.behind = "if (copies(cs)) return -7;",
       .why = "`copies(cs)` makes another call of what it rests on"},
      {.behind = "if (leads(cs)) return -7;",
       .why = "`leads(cs)` makes another call of what it rests on"}};
  for (const Case &one : kCases) {
    EXPECT_THAT(ClaimsIn(absl::StrCat(
                    "static int copies(struct state *cs) {"
                    " return fuse_copy_one(cs, NULL, 1); }"
                    "static int leads(struct state *cs) { return copies(cs); }"
                    "static int f(struct fuse_entry_out *o, struct state *cs) {"
                    " struct fuse_name_out out;"
                    " int err = fuse_copy_one(cs, &out, sizeof(out));"
                    " if (err) return err; if (out.name[0]) return -5; ",
                    one.behind, " return 0; }")),
                IsOkAndHolds(Contains(absl::StrCat(
                    "no claim fs/fuse/dir.c:f#1 then | ", one.why))))
        << one.behind;
  }
  // So it is of a lookup; what the condition does not rest on may be called.
  auto looks = [](std::string_view behind) {
    return ClaimsIn(absl::StrCat(
        "static int copies(struct state *cs) {"
        " return fuse_copy_one(cs, NULL, 1); }"
        "static int finds(struct file *file) {"
        " return fuse_ilookup(file, 2, NULL) != NULL; }"
        "static int f(struct fuse_entry_out *o, struct file *file,"
        " struct state *cs) {"
        " struct inode *inode = fuse_ilookup(file, o->nodeid, NULL);"
        " if (!inode) return -2; ",
        behind, " return 0; }"));
  };
  EXPECT_THAT(looks("if (fuse_ilookup(file, 2, NULL)) return -7;"),
              IsOkAndHolds(Contains(
                  "no claim fs/fuse/dir.c:f#1 then | behind it, "
                  "`fuse_ilookup(file, 2, NULL)` looks for one more")));
  EXPECT_THAT(looks("if (finds(file)) return -7;"),
              IsOkAndHolds(Contains(
                  "no claim fs/fuse/dir.c:f#1 then | `finds(file)` makes "
                  "another call of what it rests on")));
  EXPECT_THAT(looks("if (copies(cs)) return -7;"),
              IsOkAndHolds(Contains(
                  AllOf(StartsWith("claim fs/fuse/dir.c f_1_then |"),
                        HasSubstr("trusts fuse_ilookup claims_finds")))));
  EXPECT_THAT(ClaimsIn("static int finds(struct file *file) {"
                       " return fuse_ilookup(file, 2, NULL) != NULL; }"
                       "static int f(struct fuse_entry_out *o,"
                       " struct file *file) { if (o->nodeid) return -5;"
                       " if (finds(file)) return -7; return 0; }"),
              IsOkAndHolds(Contains(
                  AllOf(StartsWith("wrong fs/fuse/dir.c f_1_then_turned |"),
                        Not(HasSubstr("trusts"))))));
  // Where the condition rests on none, neither does the claim. One in a loop
  // is more than one.
  auto without = AllOf(StartsWith("wrong fs/fuse/dir.c f_1_then_turned |"),
                       Not(HasSubstr("trusts")));
  EXPECT_THAT(
      ClaimsIn("static int f(struct fuse_entry_out *o, struct state *cs) {"
               " struct fuse_name_out out; if (o->nodeid) return -5;"
               " while (raw()) { if (fuse_copy_one(cs, &out, sizeof(out)))"
               " return -7; } return 0; }"),
      IsOkAndHolds(Contains(without)));
  EXPECT_THAT(
      ClaimsIn("static int f(struct fuse_entry_out *o, struct state *cs) {"
               " struct fuse_name_out out; if (o->nodeid) return -5;"
               " if (fuse_copy_one(cs, o, 4)) return -7;"
               " if (fuse_copy_one(cs, &out, sizeof(out))) return -8;"
               " return 0; }"),
      IsOkAndHolds(Contains(without)));
  EXPECT_THAT(
      ClaimsIn("static int f(struct fuse_entry_out *o, struct state *cs) {"
               " if (o->nodeid) return -5;"
               " if (fuse_copy_one(cs, o, 4)) return -7; return 0; }"),
      IsOkAndHolds(Contains(without)));
}

TEST(ClaimsTest, WhatACopyBringsIsComparedToItsLastByte) {
  ASSERT_OK_AND_ASSIGN(Claims claims, AllClaimsIn(R"(
static int f(void) {
  struct fuse_name_out out;
  if (fuse_copy_one(NULL, &out, sizeof(out))) return -5;
  return 0;
}
static int g(void) {
  struct fuse_name_out out;
  int err = fuse_copy_one(NULL, &out, sizeof(out));
  if (out.name[0]) return -5;
  return 0;
})"));
  EXPECT_THAT(claims.files["fs/fuse/dir.c"],
              AllOf(HasSubstr("(((unsigned long long *)a1)[0] == "
                              "((const unsigned long long *)&g_said)[0] && "
                              "((unsigned int *)a1)[2] == "
                              "((const unsigned int *)&g_said)[2] && "
                              "((unsigned char *)a1)[12] == "
                              "((const unsigned char *)&g_said)[12])); }\n"),
                    HasSubstr("bool g_1_then_apart(void) { return 1; }\n")));
}

TEST(ClaimsTest, TheSidesAroundAConditionAreSaid) {
  EXPECT_THAT(ClaimsOfBody("if (n) { if (o->nodeid) return 1; else return 2; }"
                           " else if (o->mode) { return 3; } return raw();"),
              IsOkAndHolds(ElementsAre(
                  Claim("f_1_then", "(my_n) && (my_o->nodeid)", "got == 1"),
                  Claim("f_1_else", "(my_n) && !(my_o->nodeid)", "got == 2"),
                  Claim("f_2_then", "!(my_n) && (my_o->mode)", "got == 3"))));
}

TEST(ClaimsTest, TheFunctionsWithALoopAreNamed) {
  EXPECT_THAT(
      ClaimsIn("int g(int n) { do { n -= raw(); } while (n); return n; }"
               "int f(struct fuse_entry_out *o, struct file *file,"
               " int n) { if (o->nodeid) return 0;"
               " while (raw()) ; return g(n); }"),
      IsOkAndHolds(Contains(
          Claim("f_1_then", "(my_o->nodeid)", "got == 0", "nothing", "f, g"))));
}

TEST(ClaimsTest, WhatTheEntryDoesNotSayIsRefused) {
  struct Case {
    std::string_view before;
    std::string_view asks;
    std::string_view why;
  };
  constexpr Case kCases[] = {
      {.before = "int m = raw();",
       .asks = "o->nodeid",
       .why = "before it, `raw()` calls raw"},
      {.before = "lock(file->inode);",
       .asks = "o->nodeid",
       .why = "before it, `lock(file->inode)` calls lock"},
      {.before = "known = 1;",
       .asks = "o->nodeid",
       .why = "before it, `known = 1` changes known"},
      {.before = "o->mode = 1;",
       .asks = "o->nodeid",
       .why = "before it, `o->mode = 1` changes o->mode"},
      {.before = "if (n) { if (raw()) return 1; n = 2; }",
       .asks = "o->nodeid",
       .why = "`raw()` calls raw"},
      {.before = "if (n) return 1; else raw();",
       .asks = "o->nodeid",
       .why = "before it, `raw()` calls raw"},
      {.before = "while (n) return 1;",
       .asks = "o->nodeid",
       .why = "before it, `while (n) return 1` may leave"},
      {.before = "if (raw()) return 1;",
       .asks = "o->nodeid",
       .why = "`raw()` calls raw"},
      {.before = "n++;",
       .asks = "o->nodeid > n",
       .why = "`n` is changed before it"},
      {.before = "if ((n = n + 1)) return 1;",
       .asks = "o->nodeid",
       .why = "`(n = n + 1)` changes a variable"},
      {.before = "BUG_ON(n++);",
       .asks = "o->nodeid",
       .why = "`BUG_ON(n++)` changes a variable"},
      {.before = "int m = n++;",
       .asks = "o->nodeid > m",
       .why = "`n++` changes a variable"},
      {.before = "int m = n++;",
       .asks = "o->nodeid > n",
       .why = "`n` is changed before it"},
      {.before = "struct fuse_entry_out e = {n++};",
       .asks = "o->nodeid > n",
       .why = "`n` is changed before it"},
      {.before = "static int m = 1;",
       .asks = "o->nodeid > m",
       .why = "`m` has no value that is known"},
      {.before = "int m; m += 1;",
       .asks = "o->nodeid > m",
       .why = "`m` has no value that is known"},
      {.before = "struct { int a; } *p; p = NULL;",
       .asks = "o->nodeid > p->a",
       .why = "a type has no name"},
      {.before = "fuse_copy_one(0, o, sizeof(*o));",
       .asks = "o->nodeid",
       .why = "copies what is no variable"},
      {.before = "int m = fuse_copy_one(0, *(void **)o, 4);",
       .asks = "o->nodeid > m",
       .why = "copies what is no variable"},
      {.before = "int m; fuse_copy_one(0, &m, 2);",
       .asks = "o->nodeid",
       .why = "copies what is no variable"},
      {.before = "int m; fuse_copy_one(0, &m, n);",
       .asks = "o->nodeid",
       .why = "copies what is no variable"},
      {.before = "int m; fuse_copy_one(0, &m, 4); fuse_copy_one(0, &m, 4);",
       .asks = "o->nodeid",
       .why = "copies once more"},
      {.before = "\n#define MODE_BY(o) ((o)->mode)\n"
                 "int m; fuse_copy_one(0, &m, 4);",
       .asks = "MODE_BY(o)",
       .why = "a macro reads `mode` after a call that may change it"},
      {.before = "fuse_ilookup(0, 1, 0); fuse_ilookup(0, 2, 0);",
       .asks = "o->nodeid",
       .why = "looks for one more"},
      {.before = "int m; if (n) { m = fuse_copy_one(0, &m, 4); "
                 "if (m) return 1; }",
       .asks = "o->nodeid",
       .why = "`m` is changed before it"},
      {.before = "int m; if (n) { m = raw(); if (m) return 1; }",
       .asks = "o->nodeid",
       .why = "calls raw"},
      {.before = "int *m = NULL; fuse_ilookup(file, 1, &m);",
       .asks = "o->nodeid && m",
       .why = "`m` is changed before it"},
      {.before = "fuse_copy_finish((known = 1, NULL));",
       .asks = "o->nodeid",
       .why = "changes known"},
      {.before = "int m;",
       .asks = "o->nodeid > m",
       .why = "`m` has no value that is known"},
      {.before = "int m; int k = m;",
       .asks = "o->nodeid > k",
       .why = "`m` has no value that is known"},
      {.before = "struct { int a; } *p = NULL;",
       .asks = "o->nodeid > p->a",
       .why = "a type has no name"},
      {.before = "struct { int a; } *p;",
       .asks = "o->nodeid > sizeof(*p)",
       .why = "a type has no name"},
      {.before = "", .asks = "ONCE(o->mode)", .why = "is read by READ_ONCE"},
      {.before = "", .asks = "once(o) && n", .why = "is read by READ_ONCE"},
      {.before = "",
       .asks = "forever(o->mode)",
       .why = "calls forever, which has a loop"},
      {.before = "\n#undef BUG_ON\n#define BUG_ON(x) stop()\n BUG_ON(n);",
       .asks = "o->nodeid",
       .why = "a BUG_ON is not read"},
      {.before = "\n#undef BUG_ON\n#define BUG_ON(x) if (1 + (x)) stop()\n "
                 "BUG_ON(n);",
       .asks = "o->nodeid",
       .why = "a BUG_ON is not read"},
      {.before = "",
       .asks = "raw() && o->nodeid",
       .why = "`raw() && o->nodeid` calls raw"},
      {.before = "",
       .asks = "barred(o->mode)",
       .why = "calls barred, which has assembly"},
      {.before = "",
       .asks = "barred(ONCE(o->mode))",
       .why = "calls barred, which has assembly"},
      {.before = "",
       .asks = "counted(o->mode)",
       .why = "calls counted, which has a loop"},
      {.before = "int (*by)(void) = raw;",
       .asks = "by() && o->nodeid",
       .why = "calls by a pointer"},
      {.before = "", .asks = "MODE_OF_O() && n", .why = "a macro names `o`"},
      {.before = "BUG_ON(raw());",
       .asks = "o->nodeid",
       .why = "`BUG_ON(raw())` calls raw"},
      {.before = "int m = ({ if (o->nodeid) return -5; 1; });",
       .asks = "n",
       .why = "DeclStmt"},
  };
  for (const Case &one : kCases) {
    EXPECT_THAT(ClaimsOfBody(absl::StrCat(one.before, " if (", one.asks,
                                          ") return -5; return raw();")),
                IsOkAndHolds(ElementsAre(
                    AllOf(StartsWith("no claim fs/fuse/dir.c:f#1 then | "),
                          HasSubstr(one.why)))))
        << one.before << one.asks;
  }
}

TEST(ClaimsTest, WhatIsNoSideOfAnIfIsRefused) {
  struct Case {
    std::string_view body;
    std::string_view line;
  };
  constexpr Case kCases[] = {
      {.body = "switch (o->nodeid) { case 1: return 1; } return 0;",
       .line = "any | it is a SwitchStmt"},
      {.body = "while (n) { if (o->nodeid) return 1; } return raw();",
       .line = "then | it is in a WhileStmt"}};
  for (const Case &one : kCases) {
    EXPECT_THAT(ClaimsOfBody(one.body),
                IsOkAndHolds(ElementsAre(
                    absl::StrCat("no claim fs/fuse/dir.c:f#1 ", one.line))))
        << one.body;
  }
  EXPECT_THAT(ClaimsOfBody("if (o->nodeid) return n ? 1 : 2; return raw();"),
              IsOkAndHolds(ElementsAre(Claim("f_1_then", "(my_o->nodeid)",
                                             "got == 1 || got == 2"))));
  EXPECT_THAT(ClaimsOfBody("if (({ if (o->nodeid) return -5; n; })) return 1;"
                           " return raw();"),
              IsOkAndHolds(ElementsAre(
                  AllOf(StartsWith("no claim fs/fuse/dir.c:f#1 then | "),
                        HasSubstr("may leave")),
                  "no claim fs/fuse/dir.c:f#2 then | it is in a IfStmt")));
  EXPECT_THAT(ClaimsIn("_Bool f(struct fuse_entry_out *o, int n) {"
                       " return AND_LESS(n, o->nodeid); }"),
              IsOkAndHolds(ElementsAre(
                  "no claim fs/fuse/dir.c:f#1 holds | `AND_LESS(n, o->nodeid)` "
                  "is a part of a macro's")));
  // One that holds of each side says nothing.
  EXPECT_THAT(
      ClaimsOfBody("if (o->nodeid) return n ? 1 : 2; return 2;"),
      IsOkAndHolds(ElementsAre(
          "no claim fs/fuse/dir.c:f#1 then | the other side returns nothing "
          "else",
          Claim("f_1_else", "!(my_o->nodeid)", "got == 2"))));
  EXPECT_THAT(ClaimsIn("_Bool f(struct fuse_entry_out *o, int n) {"
                       " if (o->nodeid) return n ? 1 : 0; return raw(); }"),
              IsOkAndHolds(ElementsAre(
                  "no claim fs/fuse/dir.c:f#1 then | the other side returns "
                  "nothing else")));
  EXPECT_THAT(ClaimsOfBody("if (o->nodeid) n = raw(); return n + raw();"),
              IsOkAndHolds(IsEmpty()));
  EXPECT_THAT(
      ClaimsOfBody("if (o->nodeid) { fuse_make_bad(file->inode);"
                   " if (n) fuse_make_bad(NULL); return 1; } return raw();"),
      IsOkAndHolds(ElementsAre(
          Claim("f_1_then", "(my_o->nodeid)", "got == 1"),
          "no claim fs/fuse/dir.c:f#1 then | only what it returns is claimed, "
          "and not that `file->inode` is bad",
          HasSubstr("` may be bad"))));
}

}  // namespace
}  // namespace dcfs

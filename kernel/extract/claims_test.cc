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
using ::testing::Pair;
using ::testing::StartsWith;

constexpr std::string_view kKernel = R"(
# 1 "include/uapi/linux/fuse.h"
struct fuse_entry_out { unsigned long nodeid; unsigned mode, size; };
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

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// By what a function returns an error (failures.h), of a small inode.c with the
// shapes of the kernels' own.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/failures.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status_matchers.h"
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

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;

constexpr std::string_view kTypes = R"(
# 1 "/arch/any/include/asm/page.h"
#define PAGE_SIZE 4096
# 1 "/include/uapi/asm-generic/errno-base.h"
#define EPERM 1
# 1 "/include/linux/fs.h"
#define SB_MANDLOCK 64
# 1 "fs/fuse/inode.c"
int get_tree(int n);
void *alloc(void);
int is_bad(int n);
struct out { unsigned len; int error; };
struct req { struct out h; };
)";

// The rows of `code`, each without its KERNEL and its file.
std::vector<std::string> RowsOf(std::string_view code) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(absl::StrCat(kTypes, code), {"-std=gnu11"}, "fs/fuse/inode.c");
  EXPECT_THAT(unit, absl_testing::IsOk());
  std::vector<clang::ASTContext *> units = {&(*unit)->getASTContext()};
  std::vector<std::string> rows = FailureRows("k", units, "");
  for (std::string &row : rows) {
    row = absl::StrReplaceAll(row, {{"k fs/fuse/inode.c:f fails | ", ""}});
  }
  return rows;
}

// Those of `f`, which has `body`.
std::vector<std::string> RowsIn(std::string_view body) {
  return RowsOf(absl::StrCat("int f(int a, int b) { int err; ", body, " }"));
}

// inode.c's fuse_reconfigure, which asks nothing of a reply and sends nothing.
TEST(FailuresTest, AConditionThatReturnsAnErrorHasARow) {
  EXPECT_THAT(
      RowsIn("if (a & SB_MANDLOCK) return -22; return 0;"),
      UnorderedElementsAre("if `a & SB_MANDLOCK`, which is `a & 64` | returns "
                           "-22",
                           "else none"));
  // Another architecture may have another PAGE_SIZE.
  EXPECT_THAT(RowsIn("if (a > PAGE_SIZE) return -22; return 0;"),
              UnorderedElementsAre("if `a > PAGE_SIZE` | returns -22",
                                   "else none", "k value PAGE_SIZE | 4096"));
  // The error that a path stored before it asked, as fuse_get_tree does.
  EXPECT_THAT(RowsIn("err = -5; if (!a) goto out; err = -7; if (b) goto out;"
                     " err = 0; out: return err;"),
              UnorderedElementsAre("if `!a` | returns -5",
                                   "if `b` | returns -7", "else none"));
  EXPECT_THAT(RowsIn("switch (a) { case 1: return 0; case 2: return -5;"
                     " case 3 ... PAGE_SIZE: return -9; default: return -7; }"),
              UnorderedElementsAre("if `a` is `2` | returns -5",
                                   "if `a` is `3` to `PAGE_SIZE` | returns -9",
                                   "if `a` is no case | returns -7",
                                   "else none", "k value PAGE_SIZE | 4096"));
  EXPECT_THAT(
      RowsIn("switch (a) { case PAGE_SIZE ... 9000: return -9;"
             " default: return 0; }"),
      UnorderedElementsAre("if `a` is `PAGE_SIZE` to `9000` | returns -9",
                           "else none", "k value PAGE_SIZE | 4096"));
  // The names in what it asked of a struct that it then stores.
  EXPECT_THAT(RowsIn("extern struct req *to; extern struct out own;"
                     " if (own.error > PAGE_SIZE) return 0; to->h = own;"
                     " if (a) return -5; return 0;"),
              UnorderedElementsAre(
                  "if `a` | returns -5",
                  "else stores `error` of `own` in out.error where not "
                  "`own.error > PAGE_SIZE`",
                  "k value PAGE_SIZE | 4096"));
  // Of an error either way, what led there is what it is refused for.
  EXPECT_THAT(RowsIn("if (a) return b ? -5 : -7; return 0;"),
              UnorderedElementsAre("if `a` | returns -7 or -5", "else none"));
  // Which -1 is an error's the source says.
  EXPECT_THAT(
      RowsIn("if (a) return -EPERM; if (b) return -1; if (a > 1) return ~0;"
             " if (b > 1) return 0 - 1; return 0;"),
      UnorderedElementsAre("if `a` | returns -EPERM", "if `b` | returns -1",
                           "if `a > 1` | returns -1", "if `b > 1` | returns -1",
                           "else none"));
  EXPECT_THAT(RowsIn("return -EPERM;"), ElementsAre("else gives -EPERM"));
  EXPECT_THAT(
      RowsIn("extern int *kept; *kept = -EPERM; *kept = -1; return -5;"),
      ElementsAre("else returns -5 | else stores -1 or -EPERM in `*kept`"));
  // No path goes a side that what is known denies, nor one that Clang denies.
  EXPECT_THAT(RowsIn("err = 0; if (err) return -5;"
                     " if (sizeof(a) < 2) return -7;"
                     " if (a) return -22; return 0;"),
              UnorderedElementsAre("if `a` | returns -22", "else none"));
  // One that nobody can write is said to be there.
  EXPECT_THAT(RowsIn("asm goto(\"\" : : : : out); return 0; out: return -5;"),
              UnorderedElementsAre("by a way of an asm goto | returns -5",
                                   "else none"));
}

// What another function returned is an error where the path asked for that.
TEST(FailuresTest, AnErrorThatIsHandedOnIsOne) {
  for (std::string_view asks : {"err", "err < 0"}) {
    EXPECT_THAT(
        RowsIn(absl::StrCat("err = get_tree(a); if (", asks,
                            ") return err; return 0;")),
        UnorderedElementsAre(
            absl::StrCat("if `", asks, "` | returns what get_tree returns"),
            "else none"));
  }
  // Nobody asked: it may be one, or may not.
  EXPECT_THAT(RowsIn("return get_tree(a);"),
              ElementsAre("else gives what get_tree returns"));
  EXPECT_THAT(RowsIn("err = get_tree(a); if (err < 0) return 0; return err;"),
              IsEmpty());
  // A number without a sign is no error, and may be one once it has a sign, or
  // is a pointer: dev.h's __fuse_get_dev clears a bit of an address so.
  EXPECT_THAT(
      RowsOf("int f(unsigned a) { if (a) return a; return -5; }"
             "void *g(unsigned long a) { return (void *)(a & ~1ul); }"
             "int h(unsigned a) { int n = a; if (n < 0) return n; return 0; }"
             "int i(int a) { _Bool b = is_bad(a); return b ? b : -5; }"),
      UnorderedElementsAre(
          "unless `a` | returns -5", "else gives `a`",
          "k fs/fuse/inode.c:g fails | else gives `a & ~1ul`",
          "k fs/fuse/inode.c:h fails | if `n < 0` | returns `a`",
          "k fs/fuse/inode.c:h fails | else none",
          "k fs/fuse/inode.c:i fails | unless `b` | returns -5",
          "k fs/fuse/inode.c:i fails | else gives what is_bad returns"));
  // One that an int has no other number for is none, also where it is not 0.
  EXPECT_THAT(
      RowsOf("int f(unsigned char a) { if (a) return a; return -5; }"),
      UnorderedElementsAre("unless `a` | returns -5", "else gives `a`"));
}

// Each part of a condition is asked by itself: one that leads to the same
// `return` may return no error there, and what it may return is said.
TEST(FailuresTest, APartOfAConditionSpeaksForItself) {
  EXPECT_THAT(RowsIn("if (a || b) return -5; return 0;"),
              UnorderedElementsAre("if `a` | returns -5", "if `b` | returns -5",
                                   "else none"));
  EXPECT_THAT(RowsIn("if (a && b) return -5; return 0;"),
              UnorderedElementsAre("if `b` | returns -5", "else none"));
  EXPECT_THAT(RowsIn("err = get_tree(a); if (b || err) return err; return 0;"),
              UnorderedElementsAre(
                  "if `err` | returns what get_tree returns",
                  "else returns 0 | else gives what get_tree returns"));
}

// A 1 of a predicate is no error, nor is a size; and what a header has for
// others, as trace/define_trace.h makes it, nobody here runs.
TEST(FailuresTest, WhatMayReturnNoErrorHasNoRow) {
  EXPECT_THAT(RowsOf("void f(int a) { if (a) return; is_bad(a); }"
                     "_Bool g(int a) { return is_bad(a); }"
                     "unsigned h(int a) { if (a) return 1; return is_bad(a); }"
                     "int i(unsigned char a) { if (a > 5) return 1; return a; }"
                     "static inline int j(int a) { return a ? -5 : 0; }"),
              IsEmpty());
}

// A function that nobody is seen to call may be one of the kernel's entries.
TEST(FailuresTest, OnlyAnInlineFunctionIsKnownToBeForNobody) {
  EXPECT_THAT(RowsOf("static inline int f(int a) { return a ? -5 : 0; }"
                     "extern inline int g(int a) { return a ? -5 : 0; }"
                     "static int h(int a) { return f(a); }"),
              UnorderedElementsAre(
                  "if `a` | returns -5", "else none",
                  "k fs/fuse/inode.c:g fails | if `a` | returns -5",
                  "k fs/fuse/inode.c:g fails | else none",
                  "k fs/fuse/inode.c:h fails | else gives what f returns"));
}

// dev.c's fuse_dev_chan_new and its like return an error as a pointer.
TEST(FailuresTest, APointerMayBeAnError) {
  EXPECT_THAT(RowsOf("static void *ERR_PTR(long n) { return (void *)n; }"
                     "void *f(int a) { void *p = alloc(); if (p) return p;"
                     " if (a) return ERR_PTR(-5); return alloc(); }"),
              UnorderedElementsAre(
                  "if `a` | returns -5", "else gives what alloc returns",
                  "k fs/fuse/inode.c:ERR_PTR fails | else gives "
                  "`n`"));
  // PTR_ERR makes a long of it, and the function an int, which has each error;
  // a char has not.
  auto as = [](std::string_view type) {
    return RowsOf(
        absl::StrCat("_Bool IS_ERR(const void *p); long PTR_ERR(const void *p);"
                     "int f(int a) { void *p = alloc();"
                     " if (IS_ERR(p)) return (",
                     type, ")PTR_ERR(p); return 0; }"));
  };
  EXPECT_THAT(as("int"),
              UnorderedElementsAre(
                  "if `IS_ERR(p)` | returns what alloc returns", "else none"));
  EXPECT_THAT(as("signed char"),
              ElementsAre("else returns 0 | else gives what alloc returns"));
}

}  // namespace
}  // namespace dcfs

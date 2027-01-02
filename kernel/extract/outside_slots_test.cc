// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What fs/iomap may do with what it is given to give back (outside_slots.h):
// the kernels' shape of it, and one change at a time that keeps it, changes it
// or gives it to who is not asked.
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/outside_slots.h"

#include <array>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"

namespace dcfs {
namespace {

using ::testing::ElementsAreArray;

// `slot` is what is filled. The header has a function that is read here.
constexpr std::string_view kTypes = R"(
struct part { int n; };
struct ctx;
struct ops { int (*step)(struct ctx *); };
struct ctx { void *slot; int n; struct part part; const struct ops *ops; };
int read_here(struct ctx *c);
int read_there(struct ctx *c);
int writes_over(struct ctx *c);
int anything(void *p);
int calls(int (*f)(void *));
int run(struct ctx *c, void *given);
void *memset(void *p, int value, unsigned long size);
)";

constexpr std::string_view kFuse =
    "int go(struct ctx *c, void *p) { return run(c, p) + run(c, 0); }";

absl_nonnull std::unique_ptr<clang::ASTUnit> Parse(std::string_view code,
                                      const std::string &file) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      absl::StrCat("# 1 \"/src/include/linux/x.h\"", kTypes, "# 1 \"", file,
                   "\"\n", code),
      {"-std=gnu11"}, file);
  EXPECT_TRUE(unit.ok()) << unit.status();
  return *std::move(unit);
}

// A unit of fs/fuse, one or two of fs/iomap, and all that is refused of them.
struct Outside {
  std::string_view name;
  std::string_view iomap;
  std::vector<std::string> refused;
  std::string_view fuse = kFuse;
  std::string_view second = {};  // another unit of fs/iomap

  friend std::ostream &operator<<(std::ostream &out, const Outside &o) {
    return out << o.name;
  }
};

class OutsideSlotsTest : public ::testing::TestWithParam<Outside> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(OutsideSlotsTest, WhatIsGivenIsOnlyGivenBack) {
  constexpr auto kRows = std::to_array<KernelFunction>({
      {.name = "read_here",
       .header = "include/linux/x.h",
       .type = "int (struct ctx *)",
       .does = Handling::kReads,
       .clause = "reads it"},
      {.name = "writes_over",
       .header = "include/linux/x.h",
       .type = "int (struct ctx *)",
       .does = Handling::kWritesOver,
       .clause = "writes over it"},
  });
  std::array<RootTypeSpec, 1> roots = {{{.name = "ctx"}}};
  std::unique_ptr<clang::ASTUnit> fuse =
      Parse(GetParam().fuse, "/src/fs/fuse/a.c");
  std::unique_ptr<clang::ASTUnit> iomap =
      Parse(GetParam().iomap, "/src/fs/iomap/b.c");
  std::array<clang::ASTContext *, 1> ours = {&fuse->getASTContext()};
  std::unique_ptr<clang::ASTUnit> second =
      Parse(GetParam().second, "/src/fs/iomap/c.c");
  std::array<clang::ASTContext *, 2> others = {&iomap->getASTContext(),
                                               &second->getASTContext()};
  EXPECT_THAT(
      OutsideSlotRefusals(
          FuseProgram(ours, "/src", FuseProgram::kFuseFiles, kRows),
          FuseProgram(others, "/src", kIomapFiles, kRows),
          TrackedTypes::Build(ours, roots),
          {"ctx.slot", "two.a", "two.b", "with_union.slot", "in_struct.slot"}),
      ElementsAreArray(GetParam().refused))
      << GetParam().iomap;
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, OutsideSlotsTest,
    ::testing::Values(
        // Those of iomap_readahead, iomap_iter and iomap_file_buffered_write.
        Outside{.name = "GivenBack",
                .iomap = R"(
union other { long n; char c; };
struct part take(void);
struct ring { struct ring *next; };
struct ring ring = { &ring };
static int trace(const void *name) { return anything((void *)name); }
static int step(const struct ctx *c, void *given) {
  if (!given || c->slot == (given)) return 0;
  trace(c->ops);
  return c->ops->step((struct ctx *)c) + read_here((struct ctx *)c);
}
int run(struct ctx *c, void *given) {
  struct ctx own = { .slot = given, .n = 1 };
  struct ctx none = { .n = 1 };
  struct part *part = &c->part;
  own.slot = given;
  own.slot = 0;
  memset(&own.part, 0, sizeof(own.part));
  struct ctx first = { given };
  struct ctx *at = &first;
  struct { int n; } other;
  int *n = &other.n;
  _Bool any = at;
  at = &own;
  first.part = c->part;
  first.part = take();
  union other none_of_it = { .n = ring.next == 0 };
  if (c->slot && c->ops && any) own.n = part->n + *n;
  const struct ctx *read = &own;
  if (read != &own) none.n++;
  while (step(&own, given)) none.n++;
  return none.n + none_of_it.c;
}
int never(struct ctx *c) { return anything(c->slot); }
)",
                .refused = {}},
        Outside{.name = "GivenByFuseToAnInlineOfTheHeader",
                .iomap = "\n# 1 \"/src/include/linux/iomap.h\"\n"
                         "static inline int next(struct ctx *c) {"
                         "  return c->n;"
                         "}",
                .refused = {},
                .fuse = "int next(struct ctx *c);"
                        "int go(struct ctx *c) { return next(c); }"},
        Outside{.name = "KeepsTheSlot",
                .iomap = "void *kept;"
                         "int run(struct ctx *c, void *p) {"
                         "  kept = c->slot; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with ctx.slot than give "
                            "it back:14"}},
        Outside{.name = "KeepsTheParameterInAField",
                .iomap = "struct keep { void *kept; } keep;"
                         "int run(struct ctx *c, void *p) {"
                         "  keep.kept = p; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * that "
                            "it is given, than give it back:14"}},
        Outside{.name = "KeepsTheParameterInAList",
                .iomap = "struct keep { void *kept; };"
                         "int run(struct ctx *c, void *p) {"
                         "  struct keep keep = { .kept = p }; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * that "
                            "it is given, than give it back:14"}},
        Outside{.name = "FillsAnotherFieldWithIt",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  struct ctx own = { .ops = p }; return own.n;"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * that "
                            "it is given, than give it back:14"}},
        Outside{.name = "StepsFromTheParameter",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  return p + 1 == c->slot;"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * that "
                            "it is given, than give it back:14"}},
        Outside{.name = "GivesTheParameterAsAnother",
                .iomap = "static int take(int n, int *p) { return *p + n; }"
                         "int run(struct ctx *c, void *p) {"
                         "  return take(1, p);"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * that "
                            "it is given, than give it back:14"}},
        Outside{.name = "GivesTheSlotOn",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  return anything(c->slot);"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with ctx.slot than "
                            "give it back:14"}},
        Outside{.name = "GivesTheParameterOn",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  return anything(p);"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * "
                            "that it is given, than give it back:14"}},
        Outside{.name = "WritesThroughTheParameter",
                .iomap = "static void set(void *p) { *(int *)p = 1; }"
                         "int run(struct ctx *c, void *p) { set(p); return 0; }",
                .refused = {"fs/iomap/b.c:set: does more with p, a void * "
                            "that it is given, than give it back:14"}},
        Outside{.name = "KeepsTheParameter",
                .iomap = "void *kept;"
                         "int run(struct ctx *c, void *p) {"
                         "  kept = p; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * "
                            "that it is given, than give it back:14"}},
        Outside{.name = "FillsWithItsOwn",
                .iomap = "int n;"
                         "int run(struct ctx *c, void *p) {"
                         "  c->slot = &n; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: fills ctx.slot:14"}},
        Outside{.name = "FillsWithItsOwnInAList",
                .iomap = "int n;"
                         "int run(struct ctx *c, void *p) {"
                         "  struct ctx own = { .slot = &n }; return own.n;"
                         "}",
                .refused = {"fs/iomap/b.c:run: fills ctx.slot:14"}},
        // Of a parameter that only gets 0, too.
        Outside{.name = "ChangesTheParameter",
                .iomap = "int n;"
                         "static void set(struct ctx *c, void *p) {"
                         "  p = &n; c->slot = p;"
                         "}"
                         "int run(struct ctx *c, void *p) {"
                         "  set(c, 0); return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:set: changes p, a void * that it is "
                            "given, or takes its address:14"}},
        Outside{.name = "ChangesTheParameterByItsAddress",
                .iomap = "int n;"
                         "static void set(struct ctx *c, void *p) {"
                         "  void **at = &p; *at = &n; c->slot = p;"
                         "}"
                         "int run(struct ctx *c, void *p) {"
                         "  set(c, 0); return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:set: changes p, a void * that it is "
                            "given, or takes its address:14"}},
        // One that is in another unit, and one of a header, which each unit has.
        Outside{.name = "FillsWithItsOwnByAFunctionOfAnotherUnit",
                .iomap = "int put(struct ctx *c, void *p) {"
                         "  c->slot = p; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:put: fills ctx.slot:14"},
                .second = "int n;"
                          "int put(struct ctx *c, void *p);"
                          "int run(struct ctx *c, void *p) {"
                          "  return put(c, p) + put(c, &n);"
                          "}"},
        Outside{.name = "FillsWithItsOwnByAnInlineOfTheHeader",
                .iomap = "\n# 1 \"/src/include/linux/iomap.h\"\n"
                         "static inline int put(struct ctx *c, void *p) {"
                         "  c->slot = p; return 0;"
                         "}\n"
                         "# 1 \"/src/fs/iomap/b.c\"\n"
                         "int first(struct ctx *c, void *p) {"
                         "  return put(c, p);"
                         "}",
                .refused = {"include/linux/iomap.h:put: fills ctx.slot:16"},
                .fuse = "int first(struct ctx *c, void *p);"
                        "int run(struct ctx *c, void *p);"
                        "int go(struct ctx *c, void *p) {"
                        "  return first(c, p) + run(c, p);"
                        "}",
                .second = "\n# 1 \"/src/include/linux/iomap.h\"\n"
                          "static inline int put(struct ctx *c, void *p) {"
                          "  c->slot = p; return 0;"
                          "}\n"
                          "# 1 \"/src/fs/iomap/c.c\"\n"
                          "int n;"
                          "int run(struct ctx *c, void *p) {"
                          "  return put(c, &n);"
                          "}"},
        Outside{.name = "FillsWithAParameterOfAnotherType",
                .iomap = "static void set(struct ctx *c, int *p) {"
                         "  c->slot = p;"
                         "}"
                         "int run(struct ctx *c, void *p) {"
                         "  int n = 0; set(c, &n); return n;"
                         "}",
                .refused = {"fs/iomap/b.c:set: fills ctx.slot:14"}},
        // fs/fuse calls none of these itself.
        Outside{.name = "NamedByFuseInATable",
                .iomap = "int named(struct ctx *c) { return anything(c->slot); }",
                .refused = {"fs/iomap/b.c:named: does more with ctx.slot than "
                            "give it back:14"},
                .fuse = "int named(struct ctx *c);"
                        "const struct ops ops = { .step = named };"},
        Outside{.name = "NamedByFuseInAFunction",
                .iomap = "int named(struct ctx *c) { return anything(c->slot); }",
                .refused = {"fs/iomap/b.c:named: does more with ctx.slot than "
                            "give it back:14"},
                .fuse = "int named(struct ctx *c);"
                        "int go(struct ctx *c, struct ops *o) {"
                        "  o->step = named; return o->step(c);"
                        "}"},
        Outside{.name = "InATableThatFuseNames",
                .iomap = "static int step(struct ctx *c) {"
                         "  return anything(c->slot);"
                         "}"
                         "static const struct ops mine = { .step = step };"
                         "const struct ops *const at = &mine;",
                .refused = {"fs/iomap/b.c:step: does more with ctx.slot than "
                            "give it back:14"},
                .fuse = "extern const struct ops *const at;"
                        "int go(struct ctx *c) { return at->step(c); }"},
        Outside{.name = "FillsWithWhatFuseGivesByAPointer",
                .iomap = "int set(struct ctx *c, void *p) {"
                         "  c->slot = p; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:set: fills ctx.slot:14"},
                .fuse = "int set(struct ctx *c, void *p);"
                        "int (*const at)(struct ctx *, void *) = set;"},
        Outside{.name = "GivesTheParameterPastTheNamedOnes",
                .iomap = "static int v(int n, ...) { return n; }"
                         "int run(struct ctx *c, void *p) { return v(1, p); }",
                .refused = {"fs/iomap/b.c:run: does more with p, a void * that "
                            "it is given, than give it back:14"}},
        Outside{.name = "GivesTheStructPastTheNamedParameters",
                .iomap = "static int v(int n, ...) { return n; }"
                         "int run(struct ctx *c, void *p) { return v(1, c); }",
                .refused = {"fs/iomap/b.c:run: gives v a struct with a slot "
                            "that no parameter of it names:14"}},
        Outside{.name = "TakesTheStructFromTheUnnamedArguments",
                .iomap = "static int v(int n, ...) {"
                         "  __builtin_va_list all;"
                         "  __builtin_va_start(all, n);"
                         "  struct ctx own = __builtin_va_arg(all, struct ctx);"
                         "  return own.n;"
                         "}"
                         "int run(struct ctx *c, void *p) { return v(1); }",
                .refused = {"fs/iomap/b.c:v: takes a struct with a slot from "
                            "who is not asked:14"}},
        Outside{.name = "HasTheSlotInAUnion",
                .iomap = "struct with_union { union { void *slot; long n; }; };"
                         "int run(struct ctx *c, void *p) {"
                         "  struct with_union own = { .slot = 0 };"
                         "  own.n = 1; return 0;"
                         "}",
                .refused = {"with_union: has a slot in a union"}},
        Outside{.name = "HasTheStructInAUnion",
                .iomap = "union with_struct { struct ctx c; long n; };"
                         "int run(struct ctx *c, void *p) {"
                         "  union with_struct own; own.n = 1; return 0;"
                         "}",
                .refused = {"with_struct: has a slot in a union"}},
        Outside{.name = "FillsWithItsOwnInAStructWithNoName",
                .iomap = "struct in_struct { struct { void *slot; }; int n; };"
                         "int run(struct ctx *c, void *p) {"
                         "  struct in_struct own = { .slot = c, .n = 1 };"
                         "  return own.n;"
                         "}",
                .refused = {"fs/iomap/b.c:run: casts or copies a struct ctx:14",
                            "fs/iomap/b.c:run: fills in_struct.slot:14"}},
        Outside{.name = "TakesTheStructFromOneUnread",
                .iomap = "struct ctx make(void);"
                         "int run(struct ctx *c, void *p) {"
                         "  *c = make(); return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: takes a struct with a slot from "
                            "who is not asked:14"}},
        Outside{.name = "StepsFromAnArrayBesideTheSlot",
                .iomap = "struct two { void *a; void *b; char names[8]; };"
                         "int run(struct ctx *c, void *p) {"
                         "  struct two own = { .a = 0 };"
                         "  own.names[-1] = 0; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: takes the address of "
                            "two.names:14"}},
        Outside{.name = "GivesTheOneForTheOther",
                .iomap = "struct two { void *a; void *b; };"
                         "static void put(struct two *t, void *p, void *q) {"
                         "  t->a = p; t->b = q;"
                         "}"
                         "int pair(void *p, void *q) {"
                         "  struct two own = { .a = p, .b = q };"
                         "  put(&own, q, p); return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:pair: puts p, a void * that it is "
                            "given, in two.a and two.b",
                            "fs/iomap/b.c:pair: puts q, a void * that it is "
                            "given, in two.a and two.b"},
                .fuse = "int pair(void *p, void *q);"
                        "int go(void *p, void *q) { return pair(p, q); }"},
        Outside{.name = "FillsWithItsOwnByAParameter",
                .iomap = "int n;"
                         "static void set(struct ctx *c, void *p) {"
                         "  c->slot = p;"
                         "}"
                         "int run(struct ctx *c, void *p) {"
                         "  set(c, p); set(c, &n); return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:set: fills ctx.slot:14"}},
        Outside{.name = "FillsWithAnotherStructOfFuse",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  c->slot = p; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: fills ctx.slot:14"},
                .fuse = "int run(struct ctx *c, void *p);"
                        "int go(struct ctx *c, struct part *o) {"
                        "  return run(c, o);"
                        "}"},
        Outside{.name = "FillsWithWhatACallerUnknownGives",
                .iomap = "struct ctx *now;"
                         "static int set(void *p) { now->slot = p; return 0; }"
                         "int run(struct ctx *c, void *p) { return calls(set); }",
                .refused = {"fs/iomap/b.c:set: fills ctx.slot:14"}},
        Outside{.name = "InAFunctionOfATable",
                .iomap = "static int step(struct ctx *c) {"
                         "  return anything(c->slot);"
                         "}"
                         "static const struct ops ops = { .step = step };"
                         "int run(struct ctx *c, void *p) {"
                         "  c->ops = &ops; return c->ops->step(c);"
                         "}",
                .refused = {"fs/iomap/b.c:step: does more with ctx.slot than "
                            "give it back:14"}},
        Outside{.name = "TakesTheSlotsAddress",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  void **at = &c->slot; *at = 0; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: does more with ctx.slot than "
                            "give it back:14"}},
        Outside{.name = "TakesTheAddressBesideIt",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  int *at = &c->n; at[-1] = 0; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: takes the address of ctx.n:14"}},
        Outside{.name = "CopiesTheStruct",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  struct ctx own = *c; return own.n;"
                         "}",
                .refused = {"fs/iomap/b.c:run: casts or copies a struct "
                            "ctx:14"}},
        Outside{.name = "CastsTheStruct",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  return *(int *)c;"
                         "}",
                .refused = {"fs/iomap/b.c:run: casts or copies a struct "
                            "ctx:14"}},
        Outside{.name = "CastsAnotherToTheStruct",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  return ((struct ctx *)&c->part)->n;"
                         "}",
                .refused = {"fs/iomap/b.c:run: casts or copies a struct "
                            "part:14"}},
        // From the struct in it, and from the one around it, too.
        Outside{.name = "CastsAStructInIt",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  struct part *part = &c->part;\n"
                         "  ((void **)part)[-2] = 0; return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: casts or copies a struct "
                            "part:15"}},
        Outside{.name = "ZeroesPastAStructInIt",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  memset(&c->part, 0, sizeof(*c)); return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: casts or copies a struct "
                            "part:14"}},
        Outside{.name = "FillsAStructInItWithBytes",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  memset(&c->part, 1, sizeof(c->part)); return 0;"
                         "}",
                .refused = {"fs/iomap/b.c:run: casts or copies a struct "
                            "part:14"}},
        Outside{.name = "CastsTheStructAroundIt",
                .iomap = "struct around { int n; struct ctx all[2]; };"
                         "static int see(struct around *a) {"
                         "  return anything(a);"
                         "}"
                         "int run(struct ctx *c, void *p) { return see(0); }",
                .refused = {"fs/iomap/b.c:see: casts or copies a struct "
                            "around:14",
                            "fs/iomap/b.c:see: gives a struct with a slot to "
                            "anything of include/linux/x.h as int (void *), "
                            "which kernel_functions.cc does not have; read "
                            "its source and add a row:14"}},
        Outside{.name = "StepsFromTheStruct",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  c++;\n"
                         "  c += 1;\n"
                         "  return (c + 1)->n +\n"
                         "         c[1].n;"
                         "}",
                .refused = {"fs/iomap/b.c:run: steps from a struct with a "
                            "slot to another:14",
                            "fs/iomap/b.c:run: steps from a struct with a "
                            "slot to another:15",
                            "fs/iomap/b.c:run: steps from a struct with a "
                            "slot to another:16",
                            "fs/iomap/b.c:run: steps from a struct with a "
                            "slot to another:17"}},
        Outside{.name = "GivesTheStructToAssembly",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  int n = 0;"
                         "  asm(\"\" : \"+r\"(n));\n"
                         "  asm(\"\" : : \"r\"(c)); return n;"
                         "}",
                .refused = {"fs/iomap/b.c:run: gives a struct with a slot to "
                            "assembly:15"}},
        Outside{.name = "GivesTheStructToOneUnread",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  return read_there(c);"
                         "}",
                .refused = {"fs/iomap/b.c:run: gives a struct with a slot to "
                            "read_there of include/linux/x.h as int (struct "
                            "ctx *), which kernel_functions.cc does not "
                            "have; read its source and add a row:14"}},
        Outside{.name = "GivesTheStructToOneThatWritesOverIt",
                .iomap = "int run(struct ctx *c, void *p) {"
                         "  return writes_over(c);"
                         "}",
                .refused = {"fs/iomap/b.c:run: lets writes_over write over a "
                            "struct with a slot:14"}},
        Outside{.name = "GlobalStartsWithMoreThanWasGiven",
                .iomap = "static int junk;"
                         "static struct ctx bad = { .slot = &junk };"
                         "static struct ctx good = { .n = 1 };"
                         "int run(struct ctx *c, void *p) {"
                         "  return read_here(&bad) + read_here(&good);"
                         "}",
                .refused = {"fs/iomap/b.c:bad: fills ctx.slot:14"}},
        Outside{.name = "GlobalComparesANumberAsAPointer",
                .iomap = "static int is_signed ="
                         "    ((struct ctx *)(-1)) < (struct ctx *)1;"
                         "int run(struct ctx *c, void *p) { return is_signed; }",
                .refused = {}},
        Outside{.name = "GlobalAddsToANumberAsAPointer",
                .iomap = "static long bad = (long)((struct ctx *)64 + 1);"
                         "int run(struct ctx *c, void *p) { return bad; }",
                .refused = {"fs/iomap/b.c:bad: casts or copies a struct "
                            "ctx:14",
                            "fs/iomap/b.c:bad: steps from a struct with a "
                            "slot to another:14"}},
        Outside{.name = "GlobalStartsWithANumberAsAPointer",
                .iomap = "static struct ctx *bad = (struct ctx *)64;"
                         "int run(struct ctx *c, void *p) { return bad == c; }",
                .refused = {"fs/iomap/b.c:bad: casts or copies a struct "
                            "ctx:14"}},
        Outside{.name = "GivenByFuseToOneUnread",
                .iomap = "int run(struct ctx *c, void *p) { return 0; }",
                .refused = {"fs/fuse/a.c:go: gives a struct with a slot to "
                            "read_there of include/linux/x.h as int (struct "
                            "ctx *), which kernel_functions.cc does not "
                            "have; read its source and add a row:14"},
                .fuse = "static int own(struct ctx *c) { return c->n; }"
                        "int go(struct ctx *c) {"
                        "  return own(c) + run(c, 0) + read_there(c);"
                        "}"}),
    [](const ::testing::TestParamInfo<Outside> &param) {
      return std::string(param.param.name);
    });

}  // namespace
}  // namespace dcfs

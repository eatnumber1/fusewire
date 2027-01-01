// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a body says of the addresses its function is given (read_bodies.h): the
// kernel's own shapes, and one of each that is refused, with its own reason.
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/read_bodies.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/Frontend/ASTUnit.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/kernel_functions.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

// The lists are those of include/linux/list.h, with its READ_ONCE.
constexpr std::string_view kTypes = R"(
struct list { struct list *next, *prev; };
struct lock { int n; };
struct head { struct lock lock; struct list list; int n; struct list *more; };
struct list *somewhere;
struct lock there;
void leaf(struct lock *l);
void no_body(struct lock *l);
void frees(struct lock *l);
void takes_any(void *p);
void fill(struct list **p);
#define WRITE_ONCE(x, v) \
  do { *(volatile typeof(x) *)&(x) = (v); } while (0)
#define container_of(ptr, type, member) ({ \
  void *__mptr = (void *)(ptr); \
  ((type *)(__mptr - __builtin_offsetof(type, member))); })
#define likely(x) __builtin_expect(!!(x), 1)
static inline _Bool valid(struct list *e) {
  struct list *prev = e->prev;
  struct list *next = e->next;
  if (likely(prev->next == e && next->prev == e)) return 1;
  return 0;
}
static inline void del(struct list *prev, struct list *next) {
  next->prev = prev;
  WRITE_ONCE(prev->next, next);
}
static inline void del_entry(struct list *e) {
  if (!valid(e)) return;
  del(e->prev, e->next);
}
)";

struct Body {
  std::string_view name;
  std::string_view code;  // of `f`
  std::string_view says;  // "reads", "keeps" or why it is not known
};

constexpr auto kBodies = std::to_array<Body>({
    {.name = "Compares",
     .code = "int f(struct list *a, struct list *b) { return a == b; }",
     .says = "reads"},
    {.name = "MovesAnEntry",
     .code = "void f(struct list *e, struct list *h) {"
         " del_entry(e); h->next->prev = e; e->next = h->next;"
         " e->prev = h; WRITE_ONCE(h->next, e); }",
     .says = "keeps"},
    {.name = "AsksTheLeaf",
     .code = "void f(struct head *h) { leaf(&h->lock); h->lock.n = 1; }",
     .says = "reads"},
    {.name = "AssemblyWithoutIt",
     .code = R"(int f(struct lock *l) { int n; asm("nop" : "=r"(n)); l->n = n; return n; })",
     .says = "reads"},
    {.name = "NoBody",
     .code = "void f(struct lock *l) { no_body(l); }",
     .says = "f > no_body has no body here"},
    {.name = "Frees",
     .code = "void f(struct lock *l) { frees(l); }",
     .says = "f > frees frees it"},
    {.name = "Assembly",
     .code = R"(void f(struct lock *l) { asm("" : "+m"(l->n)); })",
     .says = "f gives an address to assembly"},
    {.name = "AnotherType",
     .code = "void f(struct list *l) { ((struct head *)l)->lock.n = 1; }",
     .says = "f makes struct head * of a struct list *"},
    {.name = "ANumber",
     .code = "long f(struct list *l) { return (long)l; }",
     .says = "f makes long of a struct list *"},
    {.name = "Moves",
     .code = "void f(struct lock *l) { (l + 1)->n = 1; }",
     .says = "f moves an address"},
    {.name = "MovesByIndex",
     .code = "void f(struct lock *l) { l[1].n = 1; }",
     .says = "f moves an address"},
    {.name = "MovesItself",
     .code = "void f(struct lock *l) { l++; l->n = 1; }",
     .says = "f moves an address"},
    {.name = "CopiesAStruct",
     .code = "void f(struct lock *l) { struct lock n = {0}; *l = n; }",
     .says = "f copies a struct"},
    {.name = "Returns",
     .code = "struct list *f(struct list *l) { return l->next; }",
     .says = "returns"},
    {.name = "AsksTheContainer",
     .code = "int f(struct list *h, struct list *e) { struct head *p;"
         " int n = 0;"
         " for (p = container_of(h->next, struct head, list);"
         "      &p->list != h;"
         "      p = container_of(p->list.next, struct head, list))"
         "   if (p->n) { h = &p->list; break; }"
         " e->next = h; return n; }",
     .says = "keeps"},
    {.name = "WritesTheContainer",
     .code = "void f(struct list *l) { struct head *p ="
         " container_of(l, struct head, list); p->n = 1; }",
     .says = "f uses what an address may not be in"},
    {.name = "GivesTheContainer",
     .code = "void f(struct list *l) { struct head *p ="
         " container_of(l, struct head, list); leaf(&p->lock); }",
     .says = "f uses what an address may not be in"},
    {.name = "AsksTheContainerAsLinux7_3",
     .code = R"(int f(struct list *h) { struct head *p = ({ _Static_assert(1, ""); (struct head *)((void *)(h->next) - __builtin_offsetof(struct head, list)); }); return p->n; })",
     .says = "reads"},
    {.name = "AContainerOfAVoidPointer",
     .code = "int f(struct lock *l) { void *v = l; struct head *p = ({"
         " (struct head *)((void *)(v) -"
         " __builtin_offsetof(struct head, list)); }); return p->n; }",
     .says = "f makes struct head * of a void *"},
    {.name = "AContainerOfAnotherType",
     .code = "int f(struct lock *l) { struct head *p ="
         " container_of(l, struct head, list); return p->n; }",
     .says = "f makes struct head * of a void *"},
    {.name = "WhatIsLeftOut",
     .code = "int f(struct lock *l) { if (0) return (long)l; return l->n; }",
     .says = "reads"},
    {.name = "AJumpIntoWhatIsLeftOut",
     .code = "int f(struct lock *l) { goto in; if (0) { in: return (long)l; }"
         " return l->n; }",
     .says = "f makes long of a struct lock *"},
    {.name = "AVoidPointer",
     .code = "void f(struct list *l) { void *p = l;"
         " ((struct head *)p)->n = 1; }",
     .says = "f makes struct head * of a void *"},
    {.name = "KeepsElsewhere",
     .code = "void f(struct list *l) { somewhere = l; }",
     .says = "f keeps an address where none that is given leads"},
    {.name = "ThroughALocal",
     .code = "void f(struct list *l) { struct list *a; struct list **p = &a;"
         " *p = l; ((struct head *)a)->lock.n = 1; }",
     .says = "f makes struct head * of a struct list *"},
    {.name = "ByAPointer",
     .code = "void f(struct lock *l, void (*g)(struct lock *)) { g(l); }",
     .says = "f gives an address to a function that has no name"},
    {.name = "Weak",
     .code = "__attribute__((weak)) void f(struct lock *l) { l->n = 1; }",
     .says = "f is weak or takes any arguments"},
    {.name = "CallsItself",
     .code = "void f(struct lock *l) { f(l); }",
     .says = "f > f calls itself"},
    {.name = "SizeOfIt",
     .code = "void f(struct lock *l) { l->n = sizeof(*l); }",
     .says = "reads"},
    {.name = "TwoContainers",
     .code = "void f(struct list *l, struct lock *k) {\n"
             " struct head *h = container_of(l, struct head, list);\n"
             " h = container_of(k, struct head, lock); h->lock.n = 1; }",
     .says = "f has two containers in one local"},
    {.name = "AComputedJump",
     .code = "void f(struct lock *l) { void *p = &&x; goto *p; x: l->n = 1; }",
     .says = "f has a IndirectGotoStmt"},
    {.name = "CleanedUp",
     .code = "void g(int *p);\n"
             "void f(struct lock *l) { int n __attribute__((cleanup(g))) = 0; l->n = n; }",
     .says = "f has a local that is cleaned up"},
    {.name = "CopiesToALocal",
     .code = "void f(struct lock *l) { struct lock k = *l; }",
     .says = "f copies a struct"},
    {.name = "CopiesByAStore",
     .code = "void f(struct lock *l, struct lock *k) { *k = *l; }",
     .says = "f copies a struct"},
    {.name = "AddsToIt",
     .code = "void f(struct lock *l) { l += 1; l->n = 1; }",
     .says = "f moves an address"},
    {.name = "StepsIt",
     .code = "void f(struct lock *l) { l++; }",
     .says = "f moves an address"},
    {.name = "TakesAway",
     .code = "long f(struct lock *l, struct lock *k) { return l - k; }",
     .says = "f moves an address"},
    {.name = "AnElement",
     .code = "void f(struct lock *l) { l[1].n = 1; }",
     .says = "f moves an address"},
    {.name = "ATypeOfItsOwn",
     .code = "int f(struct lock *l) { struct own { int a; }; return l->n; }",
     .says = "reads"},
    {.name = "InALiteral",
     .code = "void f(struct lock *l) { struct lock **a = (struct lock *[]){l}; }",
     .says = "f has an address in a CompoundLiteralExpr"},
    {.name = "AsksWhetherNull",
     .code = "int f(struct lock *l) { _Bool b = l; (void)l; return b; }",
     .says = "reads"},
    {.name = "AsksWhetherConstant",
     .code = "int f(struct lock *l) { return __builtin_constant_p(l); }",
     .says = "reads"},
    {.name = "LeftOutWithAnElse",
     .code = "int f(struct lock *l) { if (0) return 1; else return l->n; }",
     .says = "reads"},
    {.name = "AnyArguments",
     .code = "void f(struct lock *l, ...) { l->n = 1; }",
     .says = "f is weak or takes any arguments"},
    {.name = "AnArgumentByValue",
     .code = R"(int f(struct lock l, int n) { return l.n + n; })",
     .says = "f is given a struct by value"},
    {.name = "ABlockOfALabel",
     .code = R"(int f(struct list *l) { struct list *p = ({ x: l; }); return p == l; })",
     .says = "reads"},
    {.name = "ABlockOfAChoice",
     .code = R"(int f(struct list *l) { struct list *p = ({ l ? l : 0; }); return p == l; })",
     .says = "reads"},
    {.name = "ABlockOfAName",
     .code = R"(int f(struct list *l) { struct list *p = ({ l; }); return p == l; })",
     .says = "reads"},
    {.name = "ABlockThatAdds",
     .code = R"(int f(struct list *l) { struct head *p = ({ (struct head *)((void *)(l) + 8); }); return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "ABlockThatTakesANumber",
     .code = R"(int f(struct list *l) { struct head *p = ({ (struct head *)((void *)(l) - 8); }); return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "ABlockOfAPartOfAPart",
     .code = R"(int f(struct list *l) { struct head *p = ({ (struct head *)((void *)(l) - __builtin_offsetof(struct head, list.prev)); }); return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "ABlockOfAnotherOffset",
     .code = R"(int f(struct list *l) { struct head *p = ({ (struct head *)((void *)(l) - __builtin_offsetof(struct lock, n)); }); return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "ABlockThatDoesMore",
     .code = R"(int f(struct list *l) { struct head *p = ({ ; (struct head *)((void *)(l) - __builtin_offsetof(struct head, list)); }); return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "ABlockWithALocal",
     .code = R"(int f(struct list *l) { struct head *p = ({ int n; (struct head *)((void *)(l) - __builtin_offsetof(struct head, list)); }); return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "ABlockOfANumber",
     .code = R"(int f(struct list *l) { struct head *p = ({ (struct head *)((void *)((long)l + 0) - __builtin_offsetof(struct head, list)); }); return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "TheContainersPointer",
     .code = R"(struct list *f(struct list *l) { struct head *p = container_of(l, struct head, list); return p->more; })",
     .says = "f uses what an address may not be in"},
    {.name = "TwoDeclared",
     .code = R"(int f(struct list *l) { struct head *p = container_of(l, struct head, list), *q; return p->n; })",
     .says = "f makes struct head * of a void *"},
    {.name = "TheContainerElsewhere",
     .code = R"(void f(struct list *l, struct head **q) { *q = container_of(l, struct head, list); })",
     .says = "f makes struct head * of a void *"},
    {.name = "InALocalStruct",
     .code = R"(void f(struct list *l) { struct list k; k.next = l; })",
     .says = "keeps"},
    {.name = "InALocalArray",
     .code = R"(void f(struct list *l, int n) { struct list *a[2]; a[n] = l; })",
     .says = "f moves an address"},
    {.name = "TheAddressOfANumber",
     .code = R"(void f(struct lock *l) { int n; int *p = &n; *p = l->n; })",
     .says = "reads"},
    {.name = "WhatIsNotLeftOut",
     .code = R"(int f(struct lock *l) { if (1) return (long)l; return 0; })",
     .says = "f makes long of a struct lock *"},
    {.name = "CountsANumber",
     .code = R"(int f(struct lock *l) { int a[2] = {0}; int n = 0; n++; n += 1; a[n] = n + 1; return a[n] + l->n; })",
     .says = "reads"},
    {.name = "CopiesOtherStructs",
     .code = R"(int f(struct lock *l) { struct lock a = {0}; struct lock b; b = a; return b.n + l->n; })",
     .says = "reads"},
    {.name = "CopiesToAGlobal",
     .code = R"(void f(struct lock *l) { there = *l; })",
     .says = "f copies a struct"},
    {.name = "AddsItToANumber",
     .code = R"(void f(struct lock *l) { (1 + l)->n = 1; })",
     .says = "f moves an address"},
    {.name = "AStaticWithoutABody",
     .code = R"(static void own(struct lock *l); void f(struct lock *l) { own(l); })",
     .says = "f > own has no body here"},
    {.name = "ByItself",
     .code = "struct lock *f(struct lock *l) { return l; }",
     .says = "returns"},
});

std::string Says(const BodyUse &use) {
  if (!use.is_known) {
    return use.why_not;
  }
  if (use.returns) {
    return "returns";
  }
  return use.does == Handling::kReads ? "reads" : "keeps";
}

// The function with a body, or else without, that `unit` names so.
const clang::FunctionDecl *absl_nullable FunctionOf(const clang::ASTUnit &unit,
                                                    std::string_view name) {
  const clang::FunctionDecl *found = nullptr;
  for (const clang::Decl *d :
       unit.getASTContext().getTranslationUnitDecl()->decls()) {
    const auto *each = llvm::dyn_cast<clang::FunctionDecl>(d);
    if (each != nullptr && std::string_view(each->getName()) == name) {
      found = each;
    }
  }
  return found;
}

// What ReadBodies says of the `f` of `code`.
std::string SaysOf(std::string_view code) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(absl::StrCat(kTypes, code), {"-std=gnu11"}, "x.c");
  if (!unit.ok()) {
    return unit.status().ToString();
  }
  const clang::FunctionDecl *f = FunctionOf(**unit, "f");
  if (f == nullptr) {
    return "no f";
  }
  constexpr KernelFunction kLeaf = {.name = "leaf",
                                    .header = "x.h",
                                    .type = "",
                                    .does = Handling::kReads,
                                    .clause = "reads it"};
  constexpr KernelFunction kFrees = {.name = "frees",
                                     .header = "x.h",
                                     .type = "",
                                     .does = Handling::kFrees,
                                     .clause = "frees it"};
  ReadBodies bodies(
      [&](const clang::FunctionDecl &g) -> const KernelFunction *absl_nullable {
        if (g.getName() == "leaf") {
          return &kLeaf;
        }
        return g.getName() == "frees" ? &kFrees : nullptr;
      });
  return Says(bodies.Of(*f));
}

TEST(ReadBodiesTest, ReadsTheBodyOfAnotherUnit) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> one = ParseUnit(
      absl::StrCat(kTypes, "void f(struct lock *l) { no_body(l); }"
                           "void own(struct lock *l);"
                           "void g(struct lock *l) { own(l); }"),
      {"-std=gnu11"}, "x.c");
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> other = ParseUnit(
      absl::StrCat(kTypes, "void no_body(struct lock *l) { l->n = 1; }"
                           "static void own(struct lock *l) { l->n = 1; }"),
      {"-std=gnu11"}, "y.c");
  ASSERT_TRUE(one.ok()) << one.status();
  ASSERT_TRUE(other.ok()) << other.status();
  const clang::FunctionDecl *f = FunctionOf(**one, "f");
  const clang::FunctionDecl *g = FunctionOf(**one, "g");
  ASSERT_NE(f, nullptr);
  ASSERT_NE(g, nullptr);
  std::array<clang::ASTContext *, 1> more = {&(*other)->getASTContext()};
  ReadBodies bodies([](const clang::FunctionDecl &)
                        -> const KernelFunction *absl_nullable { return nullptr; },
                    more);
  EXPECT_EQ(Says(bodies.Of(*f)), "reads");
  // One that is static there is another function.
  EXPECT_EQ(Says(bodies.Of(*g)), "g > own has no body here");
}

struct Returned {
  std::string_view name;
  std::string_view code;
  std::vector<int64_t> values = {};
};

TEST(ReadBodiesTest, SaysWhichConstantsAreReturned) {
  for (const Returned &each : std::vector<Returned>{
           {.name = "AsInTheKernelsWait",
            .code = "int f(int a) { int ret = 0; if (a) ret = -512;"
                    " else a = ret; return ret; }",
            .values = {0, -512}},
           {.name = "ByThemselves",
            .code = "int f(int a) { if (a) return 1; return 0; }",
            .values = {1, 0}},
           {.name = "NotOfInt64",
            .code = "unsigned long f(int a) { if (a) return 0;"
                    " return ~0UL; }"},
           {.name = "SetToOneNotOfInt64",
            .code = "unsigned long f(void) { unsigned long r = 0; r = ~0UL;"
                    " return r; }"},
           {.name = "Whatever", .code = "int f(int a) { return a; }"},
           {.name = "AGlobal", .code = "int g; int f(void) { return g; }"},
           {.name = "ALocalThatStartsAsWhatever",
            .code = "int f(int a) { int r; r = 0; return r; }"},
           {.name = "ALocalThatIsSetToWhatever",
            .code = "int f(int a) { int r = 0; r = a; return r; }"},
           {.name = "ALocalThatIsAdded",
            .code = "int f(int a) { int r = 0; r += 1; return r; }"},
           {.name = "ALocalWhoseAddressIsTaken",
            .code = "void g(int *); int f(void) { int r = 0; g(&r);"
                    " return r; }"},
           {.name = "ANarrowerLocal",
            .code = "int f(void) { char r = 0; r = 300; return r; }"},
           {.name = "ASideEffect",
            .code = "int g(void); int f(void) { return g(), 0; }"},
           {.name = "Nothing", .code = "void f(void) { return; }"},
           {.name = "NoBody", .code = "int f(void);"},
           {.name = "AWeakBody",
            .code = "__attribute__((weak)) int f(void) { return 0; }"},
       }) {
    absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
        ParseUnit(each.code, {"-std=gnu11"}, "x.c");
    ASSERT_TRUE(unit.ok()) << unit.status();
    const clang::FunctionDecl *f = FunctionOf(**unit, "f");
    ASSERT_NE(f, nullptr);
    ReadBodies bodies(
        [](const clang::FunctionDecl &) -> const KernelFunction *absl_nullable {
          return nullptr;
        });
    EXPECT_EQ(bodies.ReturnsOf(*f), each.values) << each.name;
  }
}

// As kref_put.
TEST(ReadBodiesTest, SaysWhichParameterItCallsWithAnother) {
  for (const auto &[code, calls_second_with_first] :
       std::vector<std::pair<std::string_view, bool>>{
           {"int f(struct lock *l, void (*g)(struct lock *)) {"
            " if (l->n) { g(l); return 1; } return 0; }",
            true},
           {"void f(struct lock *l, void (*g)(struct lock *)) {"
            " if (l->n) g(l); else g((l)); }",
            false},
           {"void f(struct lock *l, void (*g)(struct lock *)) {"
            " g(l); l->n = 1; (*g)(l); }",
            false},
           {"void f(struct lock *l, struct lock *m,"
            " void (*g)(struct lock *)) { g(l); g(m); }",
            false},
           {"void f(struct lock *l, struct lock *m,"
            " void (*g)(struct lock *)) { l = m; g(l); }",
            false},
           {"void f(struct lock *l, void (*g)(struct lock *),"
            " void (*h)(struct lock *)) { g = h; g(l); }",
            false},
           {"void f(struct lock *l, void (*g)(struct lock *),"
            " void (*h)(struct lock *)) { g(l); h(l); }",
            false},
           {"void f(struct lock *l, void (*g)(struct lock *, int)) {"
            " g(l, 1); }",
            false},
           {"void (*g)(struct lock *); void f(struct lock *l) { g(l); }",
            false},
           {"void f(struct head *h, void (*g)(struct head *)) {"
            " h->more = &h->list; g(h); }",
            false},
           {"void f(struct lock *l, void (*g)(struct lock *)) {"
            " g(l); no_body(l); }",
            false},
           {"void f(struct lock *l) { leaf(l); }", false},
       }) {
    absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
        ParseUnit(absl::StrCat(kTypes, code), {"-std=gnu11"}, "x.c");
    ASSERT_TRUE(unit.ok()) << unit.status();
    constexpr KernelFunction kLeaf = {.name = "leaf",
                                      .header = "x.h",
                                      .type = "",
                                      .does = Handling::kReads,
                                      .clause = "reads it"};
    ReadBodies bodies(
        [&](const clang::FunctionDecl &g)
            -> const KernelFunction *absl_nullable {
          return g.getName() == "leaf" ? &kLeaf : nullptr;
        });
    const clang::FunctionDecl *f = FunctionOf(**unit, "f");
    ASSERT_NE(f, nullptr);
    BodyUse use = bodies.Of(*f);
    EXPECT_EQ(use.calls_back.has_value(), calls_second_with_first) << code;
    if (use.calls_back.has_value()) {
      EXPECT_EQ(use.calls_back->function, 1) << code;
      EXPECT_EQ(use.calls_back->address, 0) << code;
    }
    EXPECT_EQ(use.is_known, code.ends_with("leaf(l); }")) << code;
  }
}

TEST(ReadBodiesTest, SaysWhatBecomesOfAnAddress) {
  for (const Body &body : kBodies) {
    EXPECT_EQ(SaysOf(body.code), body.says) << body.name;
  }
}

}  // namespace
}  // namespace dcfs

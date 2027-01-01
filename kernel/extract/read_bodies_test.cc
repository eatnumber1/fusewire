// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What a body says of the addresses its function is given (read_bodies.h): the
// kernel's own shapes, and one of each that is refused, with its own reason.
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/read_bodies.h"

#include <memory>
#include <ostream>
#include <string>
#include <string_view>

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
struct head { struct lock lock; struct list list; int n; };
struct list *somewhere;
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

  friend std::ostream &operator<<(std::ostream &out, const Body &b) {
    return out << b.name;
  }
};

class ReadBodiesTest : public ::testing::TestWithParam<Body> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(ReadBodiesTest, SaysWhatBecomesOfAnAddress) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(absl::StrCat(kTypes, GetParam().code), {"-std=gnu11"}, "x.c");
  ASSERT_TRUE(unit.ok()) << unit.status();
  const clang::FunctionDecl *f = nullptr;
  for (const clang::Decl *d :
       (*unit)->getASTContext().getTranslationUnitDecl()->decls()) {
    const auto *each = llvm::dyn_cast<clang::FunctionDecl>(d);
    if (each != nullptr && each->getName() == "f") {
      f = each;
    }
  }
  ASSERT_NE(f, nullptr);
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
        return g.getName() == "leaf"    ? &kLeaf
               : g.getName() == "frees" ? &kFrees
                                        : nullptr;
      });
  const BodyUse use = bodies.Of(*f);
  EXPECT_EQ(use.returns    ? "returns"
            : use.is_known ? (use.does == Handling::kReads ? "reads" : "keeps")
                         : use.why_not,
            GetParam().says);
}

INSTANTIATE_TEST_SUITE_P(
    Bodies, ReadBodiesTest,
    ::testing::Values(
        Body{"Compares",
             "int f(struct list *a, struct list *b) { return a == b; }",
             "reads"},
        Body{"MovesAnEntry",
             "void f(struct list *e, struct list *h) {"
             " del_entry(e); h->next->prev = e; e->next = h->next;"
             " e->prev = h; WRITE_ONCE(h->next, e); }",
             "keeps"},
        Body{"AsksTheLeaf",
             "void f(struct head *h) { leaf(&h->lock); h->lock.n = 1; }",
             "reads"},
        Body{"AssemblyWithoutIt",
             "int f(struct lock *l) { int n; asm(\"nop\" : \"=r\"(n)); "
             "l->n = n; return n; }",
             "reads"},
        Body{"NoBody", "void f(struct lock *l) { no_body(l); }",
             "f > no_body has no body here"},
        Body{"Frees", "void f(struct lock *l) { frees(l); }",
             "f > frees frees it"},
        Body{"Assembly",
             "void f(struct lock *l) { asm(\"\" : \"+m\"(l->n)); }",
             "f gives an address to assembly"},
        Body{"AnotherType",
             "void f(struct list *l) { ((struct head *)l)->lock.n = 1; }",
             "f makes struct head * of a struct list *"},
        Body{"ANumber",
             "long f(struct list *l) { return (long)l; }",
             "f makes long of a struct list *"},
        Body{"Moves", "void f(struct lock *l) { (l + 1)->n = 1; }",
             "f moves an address"},
        Body{"MovesByIndex", "void f(struct lock *l) { l[1].n = 1; }",
             "f moves an address"},
        Body{"MovesItself", "void f(struct lock *l) { l++; l->n = 1; }",
             "f moves an address"},
        Body{"CopiesAStruct",
             "void f(struct lock *l) { struct lock n = {0}; *l = n; }",
             "f copies a struct"},
        Body{"Returns",
             "struct list *f(struct list *l) { return l->next; }",
             "returns"},
        Body{"AsksTheContainer",
             "int f(struct list *h, struct list *e) { struct head *p;"
             " int n = 0;"
             " for (p = container_of(h->next, struct head, list);"
             "      &p->list != h;"
             "      p = container_of(p->list.next, struct head, list))"
             "   if (p->n) { h = &p->list; break; }"
             " e->next = h; return n; }",
             "keeps"},
        Body{"WritesTheContainer",
             "void f(struct list *l) { struct head *p ="
             " container_of(l, struct head, list); p->n = 1; }",
             "f uses what an address may not be in"},
        Body{"GivesTheContainer",
             "void f(struct list *l) { struct head *p ="
             " container_of(l, struct head, list); leaf(&p->lock); }",
             "f uses what an address may not be in"},
        Body{"AsksTheContainerAsLinux7_3",
             "int f(struct list *h) { struct head *p = ({"
             " _Static_assert(1, \"\"); (struct head *)((void *)(h->next) -"
             " __builtin_offsetof(struct head, list)); }); return p->n; }",
             "reads"},
        Body{"AContainerOfAVoidPointer",
             "int f(struct lock *l) { void *v = l; struct head *p = ({"
             " (struct head *)((void *)(v) -"
             " __builtin_offsetof(struct head, list)); }); return p->n; }",
             "f makes struct head * of a void *"},
        Body{"AContainerOfAnotherType",
             "int f(struct lock *l) { struct head *p ="
             " container_of(l, struct head, list); return p->n; }",
             "f makes struct head * of a void *"},
        Body{"WhatIsLeftOut",
             "int f(struct lock *l) { if (0) return (long)l; return l->n; }",
             "reads"},
        Body{"AJumpIntoWhatIsLeftOut",
             "int f(struct lock *l) { goto in; if (0) { in: return (long)l; }"
             " return l->n; }",
             "f makes long of a struct lock *"},
        Body{"AVoidPointer",
             "void f(struct list *l) { void *p = l;"
             " ((struct head *)p)->n = 1; }",
             "f makes struct head * of a void *"},
        Body{"KeepsElsewhere", "void f(struct list *l) { somewhere = l; }",
             "f keeps an address where none that is given leads"},
        Body{"ThroughALocal",
             "void f(struct list *l) { struct list *a; struct list **p = &a;"
             " *p = l; ((struct head *)a)->lock.n = 1; }",
             "f makes struct head * of a struct list *"},
        Body{"ByAPointer",
             "void f(struct lock *l, void (*g)(struct lock *)) { g(l); }",
             "f gives an address to a function that has no name"},
        Body{"Weak",
             "__attribute__((weak)) void f(struct lock *l) { l->n = 1; }",
             "f is weak or takes any arguments"},
        Body{"CallsItself", "void f(struct lock *l) { f(l); }",
             "f > f calls itself"}),
    [](const ::testing::TestParamInfo<Body> &body) {
      return std::string(body.param.name);
    });

}  // namespace
}  // namespace dcfs

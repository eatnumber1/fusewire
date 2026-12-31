// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Unit tests for the parameterized transitive type closure (`TrackedTypes`),
// canonical kernel idiom matchers, refuse-by-default AST syntax gate
// (`RunSyntaxGate`), and shared forward CFG worklist (`cfg_worklist.h`).
// No proof: what Clang makes of C has no model to prove against. None tried.
#include "kernel/extract/syntax_gate.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/function_ref.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/cfg_worklist.h"
#include "kernel/extract/kernel_functions.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::ResultOf;

constexpr std::string_view kBaseTypes = R"(
typedef unsigned long size_t;
typedef void *fl_owner_t;
struct list_head { struct list_head *next, *prev; };
struct rb_node { unsigned long __rb_parent_color; };
struct target { int id; struct list_head link; struct rb_node rb; struct rb_node rb2; void *raw_tag; };
struct mid { struct target *t; int x; };
struct outer { struct mid *m; };
struct box { struct target val; int tag; };
struct file { int flags; void *private_data; };
struct fd { unsigned long word; };
struct file_operations {
  int (*open)(struct file *);
  int (*release)(struct file *);
};
struct dev_ctx { int fd; };
struct fsc_ctx { void **fudptr; void **other_pp; int *non_vp; };
struct wpc { void *priv; };
struct ops_tbl { void (*cb)(struct target *); void (*vcb)(void *); };
struct ret_ops { struct target *(*make)(void); };
void *kzalloc(size_t n, int gfp);
void *kmalloc(size_t n, int gfp);
void kfree(const void *p);
void kmem_cache_free(void *c, void *p);
void *ERR_PTR(long e);
_Bool IS_ERR(const void *p);
void *__builtin_memcpy(void *, const void *, size_t);
void *__builtin_memset(void *, int, size_t);
int _printk(const char *fmt, ...);
int ext_take_file(struct file *f);
void ext_take_file_val(struct file f);
int ext_take_int(int *p);
int ext_take_char(char *p);
int ext_take_void(void *p);
void *ext_ret_ptr(void);
void ext_take_target(struct target *t);
int ext_leak_target(struct target *t);
struct list_head *ext_list_leak(struct target *t);
void ext_take_target_ptr(struct target **t);
void ext_caller(void (*fn)(void *), void *arg);
void ext_take_ops(const struct ops_tbl *o);
void ext_owner(fl_owner_t id);
struct alloc_tag_counters { unsigned long bytes, calls; };
struct alloc_tag { int x; };
_Bool mem_alloc_profiling_enabled(void);
struct alloc_tag *alloc_tag_save(struct alloc_tag *t);
void alloc_tag_restore(struct alloc_tag *t, struct alloc_tag *o);
size_t size_mul(size_t a, size_t b);
size_t size_add(size_t a, size_t b);
typedef struct {} kmalloc_token_t;
void *kzalloc_noprof(size_t n, int gfp);
void *_kzalloc_noprof(size_t n, int gfp, kmalloc_token_t tok);
void *kmalloc_array(size_t n, size_t s, int gfp);
void *kmalloc_array_short(size_t n, size_t s);
void *kmalloc_badflag(size_t s, void *p);
void *kmalloc_t(struct target *t, int gfp);
int kzalloc_int(size_t s, int gfp);
struct target *ext_get_target(void);
void clean_u(int *p);
extern void __compiletime_assert_err(void) __attribute__((__error__("err")));
enum { ___GFP_ZERO_BIT = 8, ___GFP_NOFAIL_BIT = 15 };
)";

// 210-1b: fs/fuse may redefine the idiom helpers and records. kBaseTypes
// already declares the kernel forms, so this preamble replaces them.
std::string TrackedAllocTagPreamble() {
  std::string preamble(kBaseTypes);
  auto replace = [&](std::string_view from, std::string_view to) {
    size_t pos = preamble.find(from);
    EXPECT_NE(pos, std::string::npos) << from;
    if (pos != std::string::npos) {
      preamble.replace(pos, from.size(), to);
    }
  };
  replace("struct alloc_tag { int x; };",
          "struct alloc_tag { struct target *leaked; };");
  replace("struct alloc_tag *alloc_tag_save(struct alloc_tag *t);",
          "void alloc_tag_save(struct target *t);");
  replace("size_t size_mul(size_t a, size_t b);",
          "void size_mul(struct target *t);");
  return preamble;
}

absl_nonnull std::unique_ptr<clang::ASTUnit> ParseFuse(
    std::string_view code, std::string_view preamble = kBaseTypes) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> u =
      ParseUnit(absl::StrCat(preamble, code),
                {"-std=gnu11", "--target=x86_64-linux-gnu"},
                "/src/fs/fuse/test.c");
  EXPECT_TRUE(u.ok()) << u.status();
  return *std::move(u);
}

SyntaxGateResult RunGateOn(std::string_view code, SyntaxGateConfig cfg = {},
                           bool track_cb = false,
                           std::string_view preamble = kBaseTypes,
                           std::optional<std::span<const KernelFunction>>
                               known = std::nullopt) {
  std::unique_ptr<clang::ASTUnit> unit = ParseFuse(code, preamble);
  std::array<clang::ASTContext *, 1> units = {&unit->getASTContext()};
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "target", .track_pointers = true, .track_cb_tables = track_cb},
      {.name = "file", .track_pointers = false, .track_cb_tables = false},
  }};
  FuseProgram prog(units, "/src", FuseProgram::kFuseFiles, known);
  TrackedTypes types = TrackedTypes::Build(units, roots);
  cfg.opaque_slots.insert("file.private_data");
  return RunSyntaxGate(prog, types, cfg);
}

TEST(SyntaxGateTest, CanonicalIdiomsAcceptValidFormsAndRefuseBogusOffsets) {
  constexpr uint32_t kFileBit = 2U;
  SyntaxGateConfig cfg;
  cfg.allow_typed_external_roots = kFileBit;
  EXPECT_THAT(
      RunGateOn(R"(
        static struct target *from_stmt_expr(struct list_head *pos) {
          return ({
            void *__mptr = (void *)(pos);
            (struct target *)(__mptr -
                              __builtin_offsetof(struct target, link));
          });
        }
        static struct target *from_direct(struct list_head *pos) {
          return (struct target *)((void *)(pos) -
                                   __builtin_offsetof(struct target, link));
        }
        static struct target *from_list_first(struct list_head *h) {
          return ({
            struct list_head *pos = h->next;
            pos != h ? ({
              void *__mptr = (void *)(pos);
              (struct target *)(__mptr -
                                __builtin_offsetof(struct target, link));
            }) : (struct target *)0;
          });
        }
        static struct target *alloc_macro(void) {
          return ({
            (void)__builtin_expect(1, 1);
            void *p = __builtin_assume_aligned(kzalloc(sizeof(struct target), 0), 8);
            p;
          });
        }
        static struct target *comma_pdu(struct target *t) {
          return (({ if (1) {} (void)sizeof(int); }), t);
        }
        static void rb_clear(struct target *t) {
          (&t->rb)->__rb_parent_color = (unsigned long)(&t->rb);
          if ((&t->rb)->__rb_parent_color == (unsigned long)(&t->rb) ||
              (&t->rb)->__rb_parent_color != (unsigned long)(&t->rb)) {}
        }
        static struct file *from_fd(struct fd f) {
          return (struct file *)(f.word & ~3UL);
        }
        static void use_owner(fl_owner_t id, void *d, const void *s) {
          unsigned long v = (unsigned long)id;
          (void)v;
          __builtin_memcpy(d, s, 4);
        }
        static void pass_owner(struct file *f, struct target *t, void *d,
                               const void *s) {
          const struct target *ct = t;
          if (ct) {}
          use_owner((fl_owner_t)f, d, s);
          ext_take_int(&f->flags);
        }
        static struct target *from_err_ptr(void) { return ERR_PTR(-12); }
        static void one_kind(struct target *t) {
          struct { union { struct target *a; struct target *b; }; } u = {};
          u.a = t;
          u.b = u.a;
        }
        static void free_cache(void *c, struct target *t) {
          kmem_cache_free(c, t);
        }
        static size_t sizes_and_offs(struct target *t) {
          const int *ip = &t->id;
          (void)ip;
          return sizeof(struct target) + __builtin_offsetof(struct target, id);
        }
      )",
                cfg, /*track_cb=*/true)
          .refusals,
      IsEmpty());

  // Old forms the 6.18 and 7.4 kernels do not write: a tracked pointer
  // handed to container_of, or a (char *) cast of the void * temporary.
  EXPECT_THAT(
      RunGateOn(R"(
        static struct box *old_from_stmt_expr(struct target *t) {
          return ({
            void *__mptr = (void *)(t);
            (struct box *)((char *)__mptr - __builtin_offsetof(struct box, val));
          });
        }
      )",
                cfg, /*track_cb=*/true)
          .refusals,
      Contains(HasSubstr("disallowed cast of tracked type to void *")));
  EXPECT_THAT(
      RunGateOn(R"(
        static struct box *old_from_direct(struct target *t) {
          return (void *)((char *)t - __builtin_offsetof(struct box, val));
        }
      )",
                cfg, /*track_cb=*/true)
          .refusals,
      Contains(HasSubstr("disallowed pointer cast")));
  EXPECT_THAT(
      RunGateOn(R"(
        static struct target *old_from_list_first(struct list_head *h) {
          return ({
            struct list_head *pos = h->next;
            pos != h ? ({
              void *__mptr = (void *)(pos);
              (struct target *)((char *)__mptr -
                                __builtin_offsetof(struct target, link));
            }) : (struct target *)0;
          });
        }
      )",
                cfg, /*track_cb=*/true)
          .refusals,
      Contains(HasSubstr("disallowed pointer cast")));

  EXPECT_THAT(
      RunGateOn(R"(
        static struct box *bad_co(struct target *t) {
          return ({
            void *__mptr = (void *)(t);
            (struct box *)((char *)__mptr - 8);
          });
        }
      )")
          .refusals,
      Contains(HasSubstr("disallowed statement expression")));

  EXPECT_THAT(
      RunGateOn(R"(
        static struct box *bad_direct(struct target *t) {
          return (struct box *)((char *)t - (-4));
        }
      )")
          .refusals,
      Contains(HasSubstr("disallowed pointer cast")));
}

TEST(SyntaxGateTest, OpaqueSlotsAndDisjointFileOpsAreVerifiedPoint3) {
  EXPECT_THAT(
      RunGateOn(R"(
        static int reg_open(struct file *f) {
          struct target *t = kzalloc(sizeof(*t), 0);
          if (!t) return -12;
          f->private_data = t;
          return 0;
        }
        static int reg_rel(struct file *f) {
          struct target *t = f->private_data;
          kfree(t);
          return 0;
        }
        static const struct file_operations reg_ops = {
          .open = reg_open, .release = reg_rel
        };
        static int dev_open(struct file *f) {
          struct dev_ctx *d = kzalloc(sizeof(*d), 0);
          f->private_data = d;
          return 0;
        }
        static int dev_rel(struct file *f) {
          struct dev_ctx *d = f->private_data;
          kfree(d);
          return 0;
        }
        static const struct file_operations dev_ops = {
          .open = dev_open, .release = dev_rel
        };
      )")
          .refusals,
      IsEmpty());

  EXPECT_THAT(
      RunGateOn(R"(
        int reg_read(struct file *f) {
          struct target *t = f->private_data;
          return t ? t->id : 0;
        }
        void bad_store(struct file *f, struct dev_ctx *d) {
          f->private_data = d;
        }
      )")
          .refusals,
      Contains(
          HasSubstr("incompatible store into opaque slot file.private_data")));

  EXPECT_THAT(
      RunGateOn(R"(
        int read1(struct file *f) {
          struct target *t = f->private_data;
          return t ? t->id : 0;
        }
        int read2(struct file *f) {
          struct mid *m = f->private_data;
          return m ? m->x : 0;
        }
      )")
          .refusals,
      Contains(
          HasSubstr("opaque slot file.private_data read as multiple types")));

  EXPECT_THAT(
      RunGateOn(R"(
        int reg_read(struct file *f) {
          struct target *t = f->private_data;
          return t ? t->id : 0;
        }
        void raw_copy(struct file *f, void *dst) {
          __builtin_memcpy(dst, f->private_data, 16);
        }
      )")
          .refusals,
      Contains(HasSubstr("raw void * use of opaque slot file.private_data")));
}

TEST(SyntaxGateTest, DisallowsGlobalsAliasesCastsVolatileAndAsm) {
  for (const auto &[code, why] :
       std::vector<std::pair<std::string, std::string>>{
           {"struct target g_t;", "global variable of tracked type"},
           {"static struct ops_tbl mut_ops = {};",
            "non-const callback table global"},
           {"void f(void) { static struct target *s; (void)s; }",
            "static local variable of tracked type"},
           {"void f(struct target *t) { volatile struct target *v = t; (void)v; }",
            "volatile"},
           {R"(void f(struct target *t) { asm volatile("" : : "r"(t)); })",
            "inline assembly on tracked object"},
           {"void f(struct target *a, struct target *b) { *a = *b; }",
            "record assignment on tracked type"},
           {"void f(struct target *a) { struct target b = *a; b.id = 0; }",
            "whole-record copy"},
           {"void f(struct target a) { a.id = 0; }",
            "takes tracked record by value"},
           {"struct target f(struct target *a) { return *a; }",
            "returns tracked record by value"},
           {"void f(struct target *a, ...) { a->id = 0; }",
            "variadic function taking tracked type"},
           {"void f(void) { struct ops_tbl local = {}; local.cb = 0; }",
            "local callback table"},
           {"static const struct ops_tbl k_ret = {};"
            "const struct ops_tbl *f(void) { return &k_ret; }",
            "returns callback table pointer"},
           {"void f(struct target *t, void *dst) { void *p = t; (void)p; }",
            "disallowed cast of tracked type to void *"},
           {"void f(struct target *t) { ext_take_target(t); }",
            "unverified external call ext_take_target"},
           {"void f(struct target *t) { int *p = (int *)((char *)&t->id + 4); "
            "(void)p; }",
            "casts address of member target.id"},
           {"void f(struct target *t) { int *p = &t->id + 1; (void)p; }",
            "pointer arithmetic on member target.id"},
           {"void f(struct target *t) { int x = (&t->id)[1]; (void)x; }",
            "subscript on member target.id"},
           {"void f(struct target *t) { unsigned long x = (unsigned long)&t->id; (void)x; }",
            "casts address of member target.id"},
           {"void f(struct target *t) { void *arr[1] = { t }; (void)arr; }",
            "disallowed cast of tracked type to void *"},
           {R"(void f(struct target *t) { asm volatile("" : "=r"(t)); })",
            "inline assembly on tracked object"},
           {"void f(struct file *f) { ext_take_void(f); }",
            "unverified external call ext_take_void"},
           {"struct ch_f { struct file f; char c; };"
            "void f(struct ch_f *x) { ext_take_char(&x->c); }",
            "unverified external call ext_take_char"},
           {"void f(struct mid *m) { ext_take_target_ptr(&m->t); }",
            "unverified external call ext_take_target_ptr"},
           {"void f(void) { _Atomic(struct target *) at = 0; (void)at; }",
            "disallowed cast kind on tracked type"},
           {"static void f(void *p) { struct target *t = p; t->id = 0; }",
            "unverified void * cast to tracked type"},
           {"void f(struct target *volatile t) { if (t) {} }",
            "volatile reference to tracked object"},
           {"void f(struct target *t) { volatile struct target *v = t; (void)v; }",
            "volatile"},
           {"void f(void) { struct target *volatile v = 0; (void)v; }",
            "volatile tracked variable"},
           {"void f(struct target *t) { int *p = (int *)t; (void)p; }",
            "disallowed pointer cast on tracked type"},
           {"void f(struct file *f) { struct target **pp = f->private_data; (void)pp; }",
            "unverified void * cast to tracked type"},
           {"void f(struct file *f) { char *c = (char *)f->private_data; (void)c; }",
            "raw void * use of opaque slot file.private_data"},
           {"void f(struct target *a) { struct target *t = ({ a; }); if (t) {} }",
            "disallowed statement expression on tracked type"},
           {"void f(struct target *t, const struct ops_tbl *o) { o->vcb(t); }",
            "disallowed cast of tracked type to void *"},
           {"struct h { int *p; }; void f(struct h *h, struct target *t) { h->p = (void *)t; }",
            "disallowed cast of tracked type to void *"},
           {"void f(struct file *f) { struct { void *v; } s; s.v = &f->private_data; if (s.v) {} }",
            "stores address of member file.private_data"},
           {"void f(int x) { struct file *f1 = (struct file *)(x + 1); (void)f1; }",
            "disallowed cast kind on tracked type"},
           {"void f(int x) { struct file *f2 = (struct file *)(x & 1); (void)f2; }",
            "disallowed cast kind on tracked type"},
           {"void f(void) { struct file *f3 = (struct file *)0x10; if (f3) {} }",
            "disallowed cast kind on tracked type"},
           {"void f(struct dev_ctx *d) { struct file *f4 = (struct file *)(d->fd & 1); if (f4) {} }",
            "disallowed cast kind on tracked type"},
           {"void f(struct file *f, struct fsc_ctx *c) { c->fudptr = &f->private_data; void *p = *c->fudptr; (void)p; }",
            "unsafe dereference of opaque slot pointer fsc_ctx.fudptr"},
           {"void f(struct file *f, struct fsc_ctx *c, void *v) { c->fudptr = &f->private_data; *c->fudptr = v; }",
            "unsafe dereference of opaque slot pointer fsc_ctx.fudptr"},
           {"void f(struct file *f, struct fsc_ctx *c) { c->fudptr = &f->private_data; void *q = (char *)*c->fudptr + 1; (void)q; }",
            "unsafe dereference of opaque slot pointer fsc_ctx.fudptr"},
           {"void f(struct file *f, struct fsc_ctx *c) { c->fudptr = &f->private_data; void *q = 0; q = *c->fudptr; (void)q; }",
            "unsafe dereference of opaque slot pointer fsc_ctx.fudptr"},
           {"void f(struct file *f, struct fsc_ctx *c) { c->fudptr = &f->private_data; void *q = *c->fudptr + 1; (void)q; }",
            "unsafe dereference of opaque slot pointer fsc_ctx.fudptr"},
           {"void f(struct target *t) { void *p = 0; p = t; (void)p; }",
            "disallowed cast of tracked type to void *"},
           {"void f(struct target *t) { struct { int *p; } s = { .p = (void *)t }; if (s.p) {} }",
            "disallowed cast of tracked type to void *"},
           {"void f(void *p) { const struct ops_tbl *o = p; if (o) {} }",
            "disallowed pointer cast on tracked type"},
           {"void f(struct target *t) { volatile int *p = (volatile int *)t; (void)p; }",
            "disallowed pointer cast on tracked type"},
           {"void f(void *(*af)(void)) { struct target *t = af(); if (t) {} }",
            "unverified void * cast to tracked type"},
           {"void f(void *vp) { struct target *t = ({ void *p = vp; p; }); if (t) {} }",
            "unverified void * cast to tracked type"},
           {"void f(void) { struct target *t = ext_ret_ptr(); if (t) {} }",
            "unverified void * cast to tracked type"},
           {"static void take_vp(void *p) { (void)p; }"
            "void f(struct target *t) { take_vp(t); }",
            "disallowed cast of tracked type to void *"},
           {"void f(struct wpc *w) { struct target *t = w->priv; if (t) {} void *raw = w->priv; (void)raw; }",
            "raw void * use of opaque slot wpc.priv"},
           {"void f(struct wpc *w) { struct target *t = w->priv; if (t) {} void **pp = &w->priv; (void)pp; }",
            "takes address of opaque slot wpc.priv"},
           {"void f(struct wpc *w) { struct target *t = w->priv; if (t) {} struct { void *v; } s; s.v = &w->priv; if (s.v) {} }",
            "takes address of opaque slot wpc.priv"},
           {"void f(struct file *f) { struct target *t = f->private_data; if (t) {} void *q = 0; q = f->private_data; (void)q; }",
            "raw void * use of opaque slot file.private_data"},
           {"void f(struct file *f) { struct target *t = f->private_data; if (t) {} void *q = __extension__ f->private_data; (void)q; }",
            "raw void * use of opaque slot file.private_data"},
           {"void f(struct file *f) { struct target *t = f->private_data; if (t) {} void *q = f->private_data + 1; (void)q; }",
            "raw void * use of opaque slot file.private_data"},
           {"void f(struct file *f) { if (&f->private_data == 0) {} }",
            "takes address of opaque slot file.private_data"},
           {"void f(struct file *f) { struct { _Bool b; } s; s.b = &f->private_data; (void)s; }",
            "takes address of opaque slot file.private_data"},
           {R"(void f(struct target *t) { _printk("%p", t); })",
            "unverified external call _printk"},
           {"void f(struct target *t, void *d) { __builtin_memcpy(d, &t->id, 4); }",
            "byte copy __builtin_memcpy on tracked object"},
           {"void f(struct target *t) { void *p = &t->id; (void)p; }",
            "stores address of member target.id in void *"},
           {"void f(struct mid *m) { struct target **p = &m->t; (void)p; }",
            "takes address of tracked pointer field mid.t"},
           {"void f(struct target *a, struct target *b) {"
            "  struct target *c = a ? a : b; c->id = 0;"
            "}",
            "disallowed ternary on tracked type"},
           {"void f(struct target *t) { struct target *p = t + 1; p->id = 0; }",
            "disallowed binary operator on tracked object"},
           {"void f(struct target *t) { ++t; t->id = 0; }",
            "disallowed unary operator on tracked object"},
           {"void f(struct file *f, void *dst) { __builtin_memcpy(dst, f, 8); }",
            "byte copy __builtin_memcpy on tracked object"},
           {"void f(struct target *t) { __builtin_memset(t, 0, sizeof(*t)); }",
            "disallowed memset on tracked object"},
           {"struct u { union { struct target *t; void *raw; }; };"
            "void f(struct u *u) { u->t = 0; }",
            "union member access on tracked type"},
           {"void f(void (*fn)(struct target *), struct target *t) { fn(t); }",
            "indirect call on tracked object"},
           {"void f(struct file *f) { struct target *t = (struct target *)0x10; t->id = 0; }",
            "disallowed cast kind on tracked type"},
           {"void f(struct file *f, struct fsc_ctx *c, struct target *t) {"
            "  c->fudptr = &f->private_data;"
            "  *c->fudptr = t;"
            "}",
            "unsafe dereference of opaque slot pointer fsc_ctx.fudptr"},
           {"void f(struct file *f, void *dst) {"
            "  void *p = ({ (*(void *const volatile *)&f->private_data); });"
            "  __builtin_memcpy(dst, p, 8);"
            "}",
            "raw void * use of opaque slot file.private_data"},
           {"struct target *choose(struct target *a, struct target *b) {"
            "  return __builtin_choose_expr(1, a, b);"
            "}",
            "unsupported C form ChooseExpr"},
           {"int sub(struct target *a) { return a[1].id; }",
            "unsupported C form ArraySubscriptExpr"},
       }) {
    EXPECT_THAT(RunGateOn(code, {}, /*track_cb=*/true).refusals,
                Contains(HasSubstr(why)))
        << code;
  }
}

struct LoopProbe {
  static constexpr int kCap = 8;
  explicit LoopProbe(const clang::CFG *absl_nonnull c) : cfg(c) {}
  const clang::CFG *absl_nonnull cfg;
  int exit_val = -1;
  int decl_count = 0;

  void Step(const clang::CFGBlock *absl_nonnull blk, int &st,
            absl::FunctionRef<void(const clang::CFGBlock *absl_nullable,
                                   const int &)>
                push_edge) {
    for (const clang::Stmt *s : StmtsOfBlock(blk)) {
      if (const auto *ds = llvm::dyn_cast<clang::DeclStmt>(s)) {
        decl_count += static_cast<int>(VarDeclsOf(ds).size());
      }
      if (st < kCap) {
        ++st;
      }
    }
    if (blk == &cfg->getExit()) {
      exit_val = st;
    }
    for (const clang::CFGBlock::AdjacentBlock &adj : blk->succs()) {
      push_edge(adj.getReachableBlock(), st);
    }
  }
};

TEST(SyntaxGateTest, CfgWorklistConvergesOnLoopAndIntersectsMaps) {
  std::unique_ptr<clang::ASTUnit> unit = ParseFuse(R"(
    int loop_fn(int n) {
      int x = 0;
      for (int i = 0; i < n; i++) {
        x = x + 1;
      }
      return x;
    }
  )");
  std::array<clang::ASTContext *, 1> units = {&unit->getASTContext()};
  FuseProgram prog(units, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
  ASSERT_EQ(prog.functions().size(), 1U);
  std::unique_ptr<PathBody> body = PathBodyOf(prog.functions()[0]->decl);
  ASSERT_NE(body->cfg, nullptr);

  LoopProbe probe(body->cfg.get());
  RunCfgWorklist<int>(
      *body->cfg, /*entry_state=*/0,
      [](int &dst, const int &src) {
        if (src > dst) {
          dst = src;
          return true;
        }
        return false;
      },
      [&probe](const clang::CFGBlock *absl_nonnull blk, int &st,
               absl::FunctionRef<void(const clang::CFGBlock *absl_nullable,
                                      const int &)>
                   push_edge) { probe.Step(blk, st, push_edge); });
  EXPECT_EQ(probe.exit_val, LoopProbe::kCap);
  EXPECT_GT(probe.decl_count, 0);

  constexpr int kValA = 10;
  constexpr int kValB = 20;
  constexpr int kValC = 30;
  constexpr int kValOther = 99;
  constexpr int kKey2 = 2;
  constexpr int kKey3 = 3;
  absl::flat_hash_map<int, int> a = {{1, kValA}, {kKey2, kValB}, {kKey3, kValC}};
  absl::flat_hash_map<int, int> b = {{1, kValA}, {kKey2, kValOther}};
  EXPECT_TRUE(IntersectEqualMap(a, b));
  EXPECT_EQ(a.size(), 1U);
  EXPECT_EQ(a[1], kValA);
  EXPECT_FALSE(IntersectEqualMap(a, b));

  // Exercise non-CFGStmt (CFGCleanupFunction), non-VarDecl in DeclStmt, and
  // PushCfgEdge(nullptr).
  std::unique_ptr<clang::ASTUnit> clean_unit = ParseFuse(R"(
    void clean_fn(int *p);
    int with_cleanup(void) {
      typedef int local_t;
      local_t x __attribute__((cleanup(clean_fn))) = 0;
      return x;
    }
  )");
  std::array<clang::ASTContext *, 1> cu = {&clean_unit->getASTContext()};
  FuseProgram cprog(cu, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
  std::unique_ptr<PathBody> cbody = PathBodyOf(cprog.functions()[0]->decl);
  ASSERT_NE(cbody->cfg, nullptr);
  LoopProbe cprobe(cbody->cfg.get());
  RunCfgWorklist<int>(
      *cbody->cfg, 0,
      [](int &dst, const int &src) {
        if (src > dst) {
          dst = src;
          return true;
        }
        return false;
      },
      [&cprobe](const clang::CFGBlock *absl_nonnull blk, int &st,
                absl::FunctionRef<void(const clang::CFGBlock *absl_nullable,
                                       const int &)>
                    push_edge) {
        push_edge(nullptr, st);
        cprobe.Step(blk, st, push_edge);
      });
  EXPECT_GT(cprobe.decl_count, 0);
  // Also exercise VarDeclsOf on an AST DeclStmt containing a local typedef.
  for (const clang::Stmt *s : cprog.functions()[0]->stmts) {
    if (const auto *ds = llvm::dyn_cast<clang::DeclStmt>(s)) {
      (void)VarDeclsOf(ds);
    }
  }
}

TEST(SyntaxGateTest, CoversOptionsHooksOpaqueAndIdioms) {
  constexpr uint32_t kTargetBit = 1U;
  constexpr uint32_t kFileBit = 2U;

  // TrackedTypes helpers: atomic/array fields, no_ptr_from, forward decl,
  // HasValBit/HasAnyBit/IsDirectRoot/roots/all_records/null record/type.
  std::unique_ptr<clang::ASTUnit> u = ParseFuse(R"(
    struct fwd;
    struct arr_wrap { struct target arr[2]; _Atomic int a; struct fwd *fp; };
    struct no_track { struct target *t; };
    struct nested_box { struct box inner; };
    void helper(struct target *t, struct arr_wrap *w, struct nested_box *nb) {
      (void)t; (void)w; (void)nb;
    }
  )");
  std::array<clang::ASTContext *, 1> units = {&u->getASTContext()};
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "target",
       .track_pointers = true,
       .track_cb_tables = true,
       .no_ptr_from = {"no_track"}},
      {.name = "file", .track_pointers = false, .track_cb_tables = false},
  }};
  TrackedTypes types = TrackedTypes::Build(units, roots);
  EXPECT_EQ(types.roots().size(), 2U);
  EXPECT_FALSE(types.all_records().empty());
  EXPECT_FALSE(types.InfoOfRecord(nullptr).tracked());
  EXPECT_FALSE(types.InfoOfType(clang::QualType()).tracked());
  FuseProgram prog(units, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
  const clang::FunctionDecl *h = prog.functions()[0]->decl;
  EXPECT_TRUE(types.IsDirectRoot(h->getParamDecl(0)->getType(), 0));
  EXPECT_FALSE(types.IsDirectRoot(h->getParamDecl(1)->getType(), 0));
  constexpr unsigned kOutOfRangeBit = 9;
  EXPECT_FALSE(types.IsDirectRoot(h->getParamDecl(0)->getType(), kOutOfRangeBit));
  EXPECT_FALSE(types.IsDirectRoot(h->getReturnType(), 0));
  EXPECT_TRUE(types.HasValBit(h->getParamDecl(1)->getType(), 0));
  EXPECT_TRUE(types.HasAnyBit(h->getParamDecl(1)->getType(), 0));
  EXPECT_FALSE(types.records().at("no_track").tracked());
  ParentCollector root_pc;
  root_pc.TraverseStmt(const_cast<clang::Stmt *>(h->getBody()));
  EXPECT_EQ(ParentPast(h->getBody(), root_pc.parent), h->getBody());

  // Discarded global, sensitive_fns, cb_table_vars, cb_param, WRITE_ONCE,
  // READ_ONCE with compiletime_assert, fudptr valid uses, fl_owner_t refusals,
  // zero memset, printk, same-type ternary, checked StmtExpr, domain hooks.
  SyntaxGateConfig cfg;
  cfg.allow_typed_external_roots = kFileBit;
  cfg.allow_printk_roots = kFileBit;
  cfg.allow_zero_memset_roots = kTargetBit;
  cfg.allow_cb_void_params = true;
  cfg.allow_same_type_ternary = true;
  cfg.allow_checked_stmt_expr = true;
  cfg.caller_defs = {"ext_caller"};
  cfg.slots_filled_by["ext_caller 1"] = "ext_call.arg";
  cfg.opaque_slots.insert("ext_call.arg");
  cfg.opaque_slots.insert("wpc.priv");
  cfg.allowed_external_calls = {"ext_take_void", "ext_take_file"};
  EXPECT_THAT(
      RunGateOn(R"(
        void variadic_untracked(int a, ...) { (void)a; }
        extern void __compiletime_assert_0(void) __attribute__((__error__("e")));
        static int __attribute__((section(".discard.addressable"))) disc_g = 0;
        static const int __attribute__((section(".rodata"))) ro_g = 1;
        static const int *ro_alias = &ro_g;
        static int reg_open(struct file *f) {
          struct target *t = kzalloc(sizeof(*t), 0);
          if (!t) return -12;
          f->private_data = t;
          f->private_data = 0;
          return 0;
        }
        static int reg_rel(struct file *f) {
          struct target *t = f->private_data;
          if (t) kfree(t);
          if (f->private_data != 0 || f->private_data == 0) {}
          if (f->private_data && 1) {}
          if (f->private_data || 0) {}
          while (f->private_data) { break; }
          int k = f->private_data ? 1 : 0;
          (void)k;
          return 0;
        }
        static const struct file_operations reg_ops = {
          .open = reg_open, .release = reg_rel
        };
        int ext_dev_open(struct file *f) { return f->flags; }
        static int dev_open(struct file *f) {
          struct dev_ctx *d = kzalloc(sizeof(*d), 0);
          do { *(void *volatile *)&f->private_data = d; } while (0);
          return ext_dev_open(f);
        }
        static int dev_rel(struct file *f) {
          void *raw = f->private_data;
          (void)raw;
          struct dev_ctx *d = ({
            int tmp = 1 + 2;
            (void)tmp;
            (void)__builtin_expect(1, 1);
            do { if (0) __compiletime_assert_0(); } while (0);
            (*(void *const volatile *)&f->private_data);
          });
          if (d) kfree(d);
          return 0;
        }
        static void use_owner_ok(fl_owner_t id) {
          unsigned long v = (unsigned long)id;
          (void)v;
        }
        static const struct file_operations dev_ops = {
          .open = dev_open, .release = dev_rel
        };
        static const struct file_operations dev_ext_ops = {
          .open = ext_dev_open
        };
        static void cb_ok(void *arg) {
          struct mid *m = arg;
          if (m && m->t) m->t->id = 0;
        }
        static void pass_cb(void) {
          struct mid m = {};
          ext_caller(cb_ok, &m);
        }
        static void ok_misc(struct target *a, struct target *b, struct file *f,
                            struct fsc_ctx *c, struct dev_ctx *d,
                            struct ops_tbl *op_mut) {
          __builtin_memset(a, 0, sizeof(*a));
          _printk("%p", f);
          ext_take_file(f);
          ext_take_void(a);
          struct target *c0 = a ? a : (struct target *)0;
          struct target *c0b = a ? (struct target *)0 : b;
          struct target *c1 = a ? c0 : c0b;
          struct target *c2 = ({ c1->id = 1; c1; });
          c2->id = 2;
          c->fudptr = &f->private_data;
          if (c->fudptr && *c->fudptr) {
            if (*c->fudptr == (void *)1) *c->fudptr = d;
          }
          if (c->other_pp && *c->other_pp) {}
          ext_take_void(a->raw_tag);
          const struct ops_tbl *op_local = 0;
          if (op_local) {}
          *op_mut = *op_local;
          struct target t_init = { .id = 1 };
          if (t_init.id) {}
          unsigned long off = __builtin_offsetof(struct dev_ctx, fd);
          unsigned long sz = sizeof(*a);
          (void)off; (void)sz;
          _Bool bp = a;
          if (bp || a || b) {}
          struct target *err = ERR_PTR(-12);
          if (err) {}
          use_owner_ok((fl_owner_t)f);
          struct wpc w = { .priv = a };
          struct wpc w2 = { a };
          struct target *wt = w.priv;
          if (wt) wt->id = 3;
          if (w2.priv) {}
          struct target *z = (void *)0;
          if (z == (void *)0) z = 0;
          int (*fp)(struct file *) = ext_take_file;
          fp(f);
        }
      )",
                cfg, /*track_cb=*/true)
          .refusals,
      IsEmpty());
  {
    SyntaxGateConfig fcfg;
    fcfg.allow_typed_external_roots = kFileBit;
    EXPECT_THAT(
        RunGateOn("void f(struct file *f) { ext_take_int(&f->flags); }", fcfg,
                  /*track_cb=*/true)
            .refusals,
        IsEmpty());
    SyntaxGateConfig acfg;
    acfg.allow_typed_field_addr_ext_calls = true;
    EXPECT_THAT(
        RunGateOn("void f(struct target *t) { ext_take_int(&t->id); }", acfg,
                  /*track_cb=*/true)
            .refusals,
        IsEmpty());
  }

  // Negative cases for fl_owner_t misuse, unverified
  // cb_param, non-zero memset, disallowed field addr, printk on target.
}

TEST(SyntaxGateTest, CoversNegativeOptionsAndDomainHooks) {
  constexpr uint32_t kTargetBit = 1U;
  constexpr uint32_t kFileBit = 2U;
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "target", .track_pointers = true, .track_cb_tables = true},
      {.name = "file", .track_pointers = false, .track_cb_tables = false},
  }};
  for (const auto &[code, why] :
       std::vector<std::pair<std::string, std::string>>{
           {"void stored(struct fsc_ctx *c, struct file *f, void ***to) {"
            "  c->fudptr = &f->private_data;"
            "  *to = c->fudptr;"
            "}",
            "unsafe use of opaque slot pointer fsc_ctx.fudptr"},
           {"void addressed(struct fsc_ctx *c, struct file *f, void ****to) {"
            "  c->fudptr = &f->private_data;"
            "  *to = &c->fudptr;"
            "}",
            "unsafe use of opaque slot pointer fsc_ctx.fudptr"},
           {"static void bad_owner(fl_owner_t id) {"
            "  struct target *t = (struct target *)id; t->id = 0;"
            "}"
            "void pass(struct file *f) { bad_owner((fl_owner_t)f); }",
            "bad_owner: fl_owner_t goes to another type"},
           {"static void bad_owner2(fl_owner_t id, void *d) {"
            "  __builtin_memcpy(d, id, 8);"
            "}"
            "void pass(struct file *f) { bad_owner2((fl_owner_t)f, 0); }",
            "bad_owner2: fl_owner_t goes to another type"},
           {"static void bad_owner3(fl_owner_t id) {"
            "  __builtin_memset(id, 0, 8);"
            "}"
            "void pass(struct file *f) { bad_owner3((fl_owner_t)f); }",
            "bad_owner3: fl_owner_t goes to another type"},
           {"void pass(struct file *f) { ext_owner((fl_owner_t)f); }",
            "unverified external call ext_owner"},
           {"static void use_o(fl_owner_t id) { (void)id; }"
            "void pass(struct target *t) { use_o((fl_owner_t)t); }",
            "disallowed cast of tracked type to void *"},
           {"void f(struct file *f) { ext_take_void(f); }",
            "unverified external call ext_take_void"},
           {"struct ch_f { struct file f; char c; };"
            "void f(struct ch_f *x) { ext_take_char(&x->c); }",
            "unverified external call ext_take_char"},
           {"void f(struct mid *m) { ext_take_target_ptr(&m->t); }",
            "unverified external call ext_take_target_ptr"},
           {"void f(struct file *f) { struct target *t = f->private_data; if (t) {} f->private_data = (void *)1; }",
            "incompatible store into opaque slot file.private_data"},
           {"static int shared_dev(struct file *f) {"
            "  struct dev_ctx *d = 0; f->private_data = d;"
            "  long v = (long)f->private_data; return (int)v;"
            "}"
            "static const struct file_operations d_ops = { .open = shared_dev };"
            "int r_open(struct file *f) { struct target *t = f->private_data; return t ? shared_dev(f) : 0; }",
            "incompatible store into opaque slot file.private_data"},
           {"static void orphan_cb(void *p) { struct mid *m = p; m->x = 0; }",
            "unverified void * parameter cast to tracked type"},
           {"void f(struct target *t) { __builtin_memset(t, 1, sizeof(*t)); }",
            "disallowed memset on tracked object"},
           {R"(void f(struct target *t) { _printk("%p", t); })",
            "unverified external call _printk"},
           {"void f(struct file *f) { void **p = &f->private_data; (void)p; }",
            "takes address of opaque slot file.private_data"},
           {"void f(struct target *t) { int x = t->id; struct target *p = ((void)t, t); (void)x; p->id = 0; }",
            "disallowed binary operator on tracked object"},
           {"void ext_void_cb(void *p) { struct target *t = p; if (t) {} }",
            "unverified void * cast to tracked type"},
           {"void f(int c, struct target *a, struct target *b) { struct target r = c ? *a : *b; (void)r; }",
            "disallowed ternary on tracked type"},
           {"void f(struct file *f) { ext_take_file_val(*f); }",
            "unverified external call ext_take_file_val"},
           {"void f(struct file *f) { ext_take_file(f->private_data); }",
            "unverified external call ext_take_file"},
           {"void my_memset(void *p); void f(struct target *t) { my_memset(t); }",
            "disallowed memset on tracked object"},
           {"void f(void (*fp)(int, struct target *), struct target *t) { fp(1, t); }",
            "indirect call on tracked object"},
           {"void f(void (*fp)(struct file), struct file *f) { fp(*f); }",
            "indirect call on tracked object"},
           {"void f(struct file *f, struct dev_ctx *d) { struct target *t = f->private_data; struct mid *m2 = f->private_data; if (t && m2) {} f->private_data = d; }",
            "opaque slot file.private_data read as multiple types"},
           {"void f(struct target *t) { ext_take_int(&t->id); }",
            "unverified external call ext_take_int"},
           {R"(void f(struct file *f) { _printk("%p", (fl_owner_t)f); })",
            "disallowed cast of tracked type to void *"},
       }) {
    SyntaxGateConfig ncfg;
    ncfg.allow_typed_external_roots = kFileBit;
    ncfg.allow_printk_roots = kFileBit;
    ncfg.allow_zero_memset_roots = kTargetBit;
    ncfg.allow_cb_void_params = true;
    ncfg.allow_same_type_ternary = true;
    EXPECT_THAT(RunGateOn(code, ncfg, /*track_cb=*/true).refusals,
                Contains(HasSubstr(why)))
        << code;
  }

  // Domain hooks and sensitive_fns / cb_table_vars / allow_unconverted_field_addr.
  {
    std::unique_ptr<clang::ASTUnit> hu = ParseFuse(R"(
      extern struct target ext_t;
      extern const struct ops_tbl ext_tbl;
      struct plain_void { void *v; };
      struct plain_ops { void (*fn)(int); };
      static struct plain_ops mut_plain = {};
      static const struct plain_ops ro_plain = {};
      extern int ext_int;
      static void sens(struct target *t) { t->id = 0; }
      static void sens_cb(void *p) { (void)p; }
      static void non_sens(struct target *t) { t->id = 0; }
      static const struct ops_tbl tbl = { .cb = sens };
      static const struct ops_tbl *alias_g = &tbl;
      static void (*bad_g)(struct target *) = sens;
      const struct plain_ops *bad_ret_plain(void) { return &ro_plain; }
      struct target *ok_ret_local(struct target *t) {
        struct target local = {};
        if (t) return t;
        return &local;
      }
      void ok_addr_plain(void) { const struct plain_ops *p = &ro_plain; if (p) {} }
      void bad_addr_ext(void) { struct target *p = &ext_t; if (p) {} }
      void ext_set(void (*fn)(void *));
      void bad_pass_sens_other(void) { ext_set(sens_cb); }
      void bad_pass_sens_ind(void (*fp)(void (*)(void *))) { fp(sens_cb); }
      void take_field_addr(struct target *t) {
        int *p = &t->id;
        (void)p;
      }
      void call_sens(struct target *t) { sens(t); ext_int = 1; }
      void ok_non_sens(void) {
        void (*p)(struct target *) = non_sens;
        (void)p;
      }
      void ok_ops_arg(void) { ext_take_ops(&tbl); }
      void pass_sens_ok(void) { ext_caller(sens_cb, 0); }
      void escape_sens(void) { void *fp = sens; (void)fp; }
      const int *ok_ret_other(void) { static const int k = 0; return &k; }
      void *ok_ret_null(void) { return 0; }
      void ok_call_cb(const struct ops_tbl *o, struct target *t, int x,
                      struct plain_void *pv) {
        typedef struct target local_target_t;
        (void)sizeof(local_target_t);
        o->cb(t);
        asm volatile("" : : "r"(x));
        ext_take_void(pv->v);
        struct target *u = &(*t);
        (void)u;
      }
      void bad_mut_cb(struct ops_tbl *o) { o->cb = sens; }
      void bad_vol_cast(struct target *t) {
        if ((volatile struct target *)t) {}
      }
      void bad_vol_ref(struct target *t) {
        struct target *p = t;
        ((volatile struct target *)p)->id = 0;
      }
      void bad_deref(struct target *t) { *t; }
      void bad_sub_member(struct target *t) { int x = (&t->id)[1]; (void)x; }
      void ok_box_field_addr(struct box *b) {
        struct target *tp = &b->val;
        tp->id = 0;
      }
      void ok_field_to_void_field(struct target *t, struct wpc *w) {
        w->priv = &t->id;
        if (w->priv) {}
      }
      void ok_ternary_untracked(struct target *t) {
        int x = t ? 1 : 2;
        (void)x;
      }
      void bad_global_ref(void) { ext_t.id = 0; }
      static int ctrl_open(struct file *f) {
        long v = (long)((f->private_data));
        (void)v;
        return 0;
      }
      static const struct file_operations ctrl_ops = { .open = ctrl_open };
      static int reg_r(struct file *f) {
        struct target *t = f->private_data;
        return t ? t->id : 0;
      }
      static const struct file_operations reg2_ops = { .open = reg_r };
    )");
    std::array<clang::ASTContext *, 1> hunits = {&hu->getASTContext()};
    FuseProgram hprog(hunits, "/src", FuseProgram::kFuseFiles,
                      /*known=*/std::nullopt);
    TrackedTypes htypes = TrackedTypes::Build(hunits, roots);
    SyntaxGateConfig hcfg;
    hcfg.allow_unconverted_field_addr = false;
    hcfg.allow_cb_void_params = true;
    hcfg.caller_defs = {"ext_caller"};
    hcfg.slots_filled_by["ext_caller 1"] = "ext_call.arg";
    hcfg.opaque_slots.insert("ext_call.arg");
    hcfg.allowed_external_calls = {"ext_take_void", "ext_take_ops"};
    hcfg.opaque_slots.insert("file.private_data");
    for (const auto &fp : hprog.functions()) {
      if (fp->decl->getName() == "sens" || fp->decl->getName() == "sens_cb") {
        hcfg.sensitive_fns.insert(fp.get());
      }
    }
    for (const clang::VarDecl *v : hprog.variables()) {
      if (v->getName() == "tbl" || v->getName() == "mut_plain" ||
          v->getName() == "ro_plain") {
        hcfg.cb_table_vars.insert(v->getCanonicalDecl());
      }
    }
    SyntaxGateResult hres = RunSyntaxGate(hprog, htypes, hcfg);
    SyntaxGateConfig hcfg_no_cb = hcfg;
    hcfg_no_cb.allow_cb_void_params = false;
    EXPECT_THAT(RunSyntaxGate(hprog, htypes, hcfg_no_cb).refusals,
                Contains(HasSubstr("address of sensitive function sens_cb")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("non-const callback table global")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("returns callback table pointer")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("callback table aliased in another global")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("sensitive function stored in non-cb-table")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("takes address of member target.id")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("address of sensitive function sens taken")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("mutation of callback table field")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("volatile cast on tracked type")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("whole-record copy of tracked type")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("disallowed address-of on tracked object")));
    EXPECT_THAT(hres.refusals,
                Contains(HasSubstr("access to tracked global ext_t")));
  }

  // Exercise direct canonical matcher edge cases.
}

TEST(SyntaxGateTest, CoversCanonicalMatcherEdgeCases) {
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "target", .track_pointers = true, .track_cb_tables = true},
      {.name = "file", .track_pointers = false, .track_cb_tables = false},
  }};
  {
    std::unique_ptr<clang::ASTUnit> eu = ParseFuse(R"(
      struct nested_box { struct box b; };
      struct fwd_only;
      struct has_fwd { struct fwd_only *p; };
      void non_matching_idioms(struct list_head *h, struct target *t,
                               struct file *f, struct ops_tbl *o,
                               void (*fn)(void), int x, void *vp, char *cp) {
        const struct ops_tbl local_c = {};
        struct ops_tbl mut_c = {};
        struct rb_node local_rb = {};
        struct rb_node *rbp = &t->rb;
        void *ext_m = (void *)h;
        void **vpp = 0;
        _Complex double cz = 0;
        rbp->__rb_parent_color = (unsigned long)(&t->rb);
        (&local_rb)->__rb_parent_color = (unsigned long)(&local_rb);
        (&t->rb)->__rb_parent_color = (unsigned long)(&t->rb2);
        (&t->rb)->__rb_parent_color = 0;
        ({ if (x) {} });
        ({ int a = 1; (void)a; });
        ({ int a = 1; a; });
        ({ t->id = 1; (struct box *)t; });
        ({ int k = 0; (void)k; (struct box *)((char *)t - 0); });
        ({ int k = 0; (struct target *)((char *)ext_m - 8); });
        ({ (struct box *)((char *)t + 4); });
        ({ (struct box *)((char *)t - x); });
        ({ (struct box *)((char *)t - (-1)); });
        ({ (struct fwd_only *)((char *)t - 0); });
        ({ (struct box *)(x - 0); });
        ({ h ? (struct target *)0 : (struct target *)0; });
        ({ h ? (struct target *)0 : (struct target *)1; });
        ({ typedef int tt; struct target *q = 0; h ? ({ void *p = (void *)h; (struct target *)((char *)p - 8); }) : (struct target *)0; });
        ({ int *ip = 0; h ? ({ void *p = (void *)h; (struct target *)((char *)p - 8); }) : (struct target *)0; });
        ({ int k = 0; k ? ({ void *p = (void *)h; (struct target *)((char *)p - 8); }) : (struct target *)0; });
        ({ if (x) {} h ? ({ void *p = (void *)h; (struct target *)((char *)p - 8); }) : (struct target *)0; });
        ({ void *p = (void *)t; p; });
        ({ fn(); kzalloc(8, 0); });
        ({ ext_take_target(t); kzalloc(8, 0); });
        ({ void *q = ext_ret_ptr(); (void)q; kzalloc(8, 0); });
        ({ int a = 0; a = 1; (*(void *const volatile *)&f->private_data); });
        ({ fn(); (*(void *const volatile *)&f->private_data); });
        ({ ext_take_file(f); (*(void *const volatile *)&f->private_data); });
        ({ (*(void *const volatile *)&t->id); });
        ({ (*(void *const volatile *)&vp); });
        ({ (*(void *const volatile *)vpp); });
        ({ ++vp; });
        ({ (void *)vp; });
        do { int k = x + 1; (void)k; } while (0);
        do { __real__ cz = 1.0; } while (0);
        do { *(void *volatile *)&f->private_data = 0; *(void *volatile *)&f->private_data = 0; } while (0);
        do { *(void *volatile *)vpp = 0; } while (0);
        do { x = 1; x = 2; } while (0);
        do { x += 1; } while (0);
        do { *(int *)&x = 1; } while (0);
        do { *(void **)&vp = 0; } while (0);
        do { *(int *)&t->id = 1; } while (0);
        do { *(struct ops_tbl *volatile *)&o = o; } while (0);
        do { *(const struct ops_tbl *volatile *)&o = &local_c; } while (0);
        do { *(const struct ops_tbl *volatile *)&o = &mut_c; } while (0);
        do { *(const struct ops_tbl *volatile *)&o = (const struct ops_tbl *)0; } while (0);
        void *a1 = kmalloc(16, x + 1);
        void *a2 = kmalloc(16, +x);
        void *a3 = kmalloc(16, -x);
        void *a4 = kmalloc(16, x & 1);
        (void)a1; (void)a2; (void)a3; (void)a4;
        struct target *c = (void *)((char *)0 - 4);
        struct box *c1 = (void *)((char *)t - x);
        struct box *c1b = (void *)(cp - 0);
        struct fwd_only *c2 = (void *)((char *)t - 0);
        (void)c; (void)c1; (void)c1b; (void)c2;
      }
      void domain_fn(int x) {
        ;
        while (x) { break; }
      }
    )");
    std::array<clang::ASTContext *, 1> eunits = {&eu->getASTContext()};
    FuseProgram eprog(eunits, "/src", FuseProgram::kFuseFiles,
                      /*known=*/std::nullopt);
    TrackedTypes etypes = TrackedTypes::Build(eunits, roots);
    SyntaxGateConfig ecfg;
    auto domain_stmt = [](const clang::Stmt *absl_nonnull s,
                          const FuseFunction &) -> std::string {
      return llvm::isa<clang::BreakStmt>(s) ? "domain break" : "";
    };
    ecfg.check_domain_stmt = domain_stmt;
    EXPECT_THAT(RunSyntaxGate(eprog, etypes, ecfg).refusals,
                Contains(HasSubstr("domain break")));
    const clang::ASTContext &ectx = eu->getASTContext();
    std::vector<bool> got_co;
    std::vector<bool> got_list;
    std::vector<bool> got_alloc;
    std::vector<bool> got_wo;
    std::vector<bool> got_comma;
    for (const clang::Stmt *s : eprog.functions()[0]->stmts) {
      if (const auto *se = llvm::dyn_cast<clang::StmtExpr>(s)) {
        got_co.push_back(CanonicalContainerOf(se, ectx).has_value());
        got_list.push_back(IsListFirstEntryOrNull(se, ectx).has_value());
        got_alloc.push_back(
            AllocStmtExprZeroed(se, eprog, etypes, ectx).has_value());
      } else if (const auto *ds = llvm::dyn_cast<clang::DoStmt>(s)) {
        got_wo.push_back(WriteOnceConstCbTableCast(ds, etypes, ectx) != nullptr);
      } else if (const auto *bin = llvm::dyn_cast<clang::BinaryOperator>(s)) {
        got_comma.push_back(IsSafeListComma(bin, etypes));
      } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
        if (const clang::FunctionDecl *cf = call->getDirectCallee();
            cf != nullptr && NameOf(cf) == "kmalloc") {
          EXPECT_EQ(AllocCallZeroed(call, cf, eprog, ectx), false);
        }
      }
    }
    // Inner container_of forms still match; the outer non-matching idioms do
    // not. List, alloc, WRITE_ONCE and comma match none of these cases.
    EXPECT_EQ(got_co, (std::vector<bool>{
                          false, false, false, false, false, false, false,
                          false, false, false, false, false, false, false, true,
                          false, true,  false, true,  false, true,  false, false,
                          false, false, false, false, false, false, false, false,
                          false, false}));
    EXPECT_EQ(got_list, std::vector<bool>(33, false));
    EXPECT_EQ(got_alloc, std::vector<bool>(33, false));
    EXPECT_EQ(got_wo, std::vector<bool>(13, false));
    EXPECT_EQ(got_comma, std::vector<bool>(38, false));
    // Nested field offset in HasFieldAtOffset.
    for (const clang::RecordDecl *r : etypes.all_records()) {
      if (r->getName() == "nested_box") {
        const clang::FieldDecl *bf = FieldNamed(r, "b");
        ASSERT_NE(bf, nullptr);
        const clang::RecordDecl *box_r = bf->getType()->getAsRecordDecl();
        const clang::FieldDecl *vf = FieldNamed(box_r, "val");
        ASSERT_NE(vf, nullptr);
        EXPECT_TRUE(HasFieldAtOffset(r, 0, vf->getType()));
      }
    }
  }
}

TEST(SyntaxGateTest, RefusesReview210FindingsAndAcceptsKernelMacros) {
  // Finding 1: WRITE_ONCE / READ_ONCE must reject hidden side effects,
  // non-zero loop conditions, and non-direct address forms.
  for (const auto &[code, why] :
       std::vector<std::pair<std::string, std::string>>{
           {"void f(struct file *file, struct target *ff) {"
            "  do { ext_take_target(ff);"
            "       *(void *volatile *)&file->private_data = ff; } while (0);"
            "}",
            "unverified external call ext_take_target"},
           {"void f(struct file *file, struct target *ff) {"
            "  do { *(void *volatile *)&file->private_data = ff; }"
            "  while (ext_leak_target(ff));"
            "}",
            "takes address of opaque slot file.private_data"},
           {"void f(struct target *ff) {"
            "  do { } while (ext_leak_target(ff));"
            "}",
            "unverified external call ext_leak_target"},
           {"void f(struct file *file, struct target *ff) {"
            "  do { *(void *volatile *)(&file->private_data + 0) = ff; }"
            "  while (0);"
            "}",
            "pointer arithmetic on member file.private_data"},
           {"void f(struct file *file, struct target *ff) {"
            "  do { *(void *volatile *)(char *)&file->private_data = ff; }"
            "  while (0);"
            "}",
            "casts address of member file.private_data"},
           {"void f(struct file *file, struct target *ff) {"
            "  void *p = ({"
            "    ext_take_target(ff);"
            "    (*(void *const volatile *)&file->private_data);"
            "  });"
            "  (void)p;"
            "}",
            "unverified external call ext_take_target"},
           {"static void cb(struct target *t) { t->id = 0; }"
            "static const struct ops_tbl k_o = { .cb = cb };"
            "void f(const struct ops_tbl **dst, struct target *ff) {"
            "  do { ext_take_target(ff);"
            "       *(const struct ops_tbl *volatile *)dst = &k_o; } while (0);"
            "}",
            "unverified external call ext_take_target"},
           // Finding 2: container_of / list_first_entry_or_null purity, byte
           // scaling, and condition matching.
           {"struct box *f(struct target *ff) {"
            "  return ({"
            "    int ignored __attribute__((unused)) = ext_leak_target(ff);"
            "    (struct box *)((char *)ff -"
            "                   __builtin_offsetof(struct box, val));"
            "  });"
            "}",
            "disallowed statement expression"},
           {"struct box *f(struct target *ff) {"
            "  return ({"
            "    struct target *__mptr = ff;"
            "    (struct box *)(__mptr - __builtin_offsetof(struct box, val));"
            "  });"
            "}",
            "disallowed statement expression"},
           {"struct box *f(struct target *ff) {"
            "  return (struct box *)(ff - 0);"
            "}",
            "disallowed pointer cast"},
           {"struct target *f(struct list_head *h, int cond) {"
            "  return ({"
            "    struct list_head *pos = h->next;"
            "    cond ? ({"
            "      void *__mptr = (void *)pos;"
            "      (struct target *)((char *)__mptr -"
            "                        __builtin_offsetof(struct target, link));"
            "    }) : (struct target *)0;"
            "  });"
            "}",
            "disallowed statement expression"},
           {"struct target *f(struct list_head *h, struct target *ff) {"
            "  return ({"
            "    struct list_head *pos = ext_list_leak(ff);"
            "    pos != h ? ({"
            "      void *__mptr = (void *)pos;"
            "      (struct target *)((char *)__mptr -"
            "                        __builtin_offsetof(struct target, link));"
            "    }) : (struct target *)0;"
            "  });"
            "}",
            "disallowed statement expression"},
           // Finding 3: AllocStmtExprZeroed single alloc + exact return,
           // and fs/fuse-defined allocator rejected.
           {"struct target *f(struct file *file, struct target *ff) {"
            "  return ({"
            "    void *tmp __attribute__((unused)) = kzalloc(sizeof(*ff), 0);"
            "    file->private_data = ff;"
            "    (void *)ff;"
            "  });"
            "}",
            "unverified void * cast to tracked type"},
           {"struct target *f(struct file *file, struct target *ff) {"
            "  return ({"
            "    void *tmp = kzalloc(sizeof(*ff), 0);"
            "    file->private_data = ff;"
            "    tmp;"
            "  });"
            "}",
            "unverified void * cast to tracked type"},
           {"struct target *f(void) {"
            "  return ({"
            "    void *a = kzalloc(sizeof(struct target), 0);"
            "    void *b = kzalloc(sizeof(struct target), 0);"
            "    (void)a;"
            "    b;"
            "  });"
            "}",
            "unverified void * cast to tracked type"},
           {"static void *kvzalloc(size_t n, int gfp) {"
            "  (void)n; (void)gfp; return (void *)0;"
            "}"
            "struct target *f(void) {"
            "  return kvzalloc(sizeof(struct target), 0);"
            "}",
            "unverified void * cast to tracked type"},
           // Finding 4: Unlisted void * field store and raw read after store.
           {"struct stash_box { void *p; };"
            "void f(struct stash_box *b, struct target *ff) {"
            "  b->p = ff;"
            "  ext_take_void(b->p);"
            "}",
            "disallowed cast of tracked type to void *"},
           {"struct stash_box { void *p; };"
            "void f(struct target *ff) {"
            "  struct stash_box b = { .p = ff };"
            "  ext_take_void(b.p);"
            "}",
            "disallowed cast of tracked type to void *"},
           {"struct stash_box { void *p; };"
            "void f(struct stash_box *b, struct target *ff) {"
            "  do { *(void *volatile *)&b->p = ff; } while (0);"
            "  ext_take_void(b->p);"
            "}",
            "disallowed cast of tracked type to void *"},
           {"void f(struct file *file, struct target *ff) {"
            "  file->private_data = ff;"
            "  ext_take_void(file->private_data);"
            "}",
            "raw void * use of opaque slot file.private_data"},
           // Finding 5: Global initializer receives full gate checks.
           {"extern struct target ext_t;"
            "static void *anchor = &ext_t.id;",
            "fs/fuse/test.c:anchor: takes address of member target.id"},
           {"extern struct target ext_t;"
            "static int *anchor_i = &ext_t.id;",
            "fs/fuse/test.c:anchor_i: takes address of member target.id"},
           {"static void *anchor_null = &((struct target *)0)->id;",
            "fs/fuse/test.c:anchor_null: takes address of member target.id"},
           // Pure idiom array subscript: `(&t->link)[i]` and tracked `t[i]`
           // are refused.
           {"struct target *f(struct target *t, int i) {"
            "  return ({ void *__mptr = (void *)(&t->link)[i].next;"
            "    (struct target *)((char *)__mptr -"
            "      __builtin_offsetof(struct target, link)); });"
            "}",
            "disallowed statement expression on tracked type"},
           {"struct target *f(struct target *arr, int i) {"
            "  return ({ void *__mptr = (void *)arr[i].link.next;"
            "    (struct target *)((char *)__mptr -"
            "      __builtin_offsetof(struct target, link)); });"
            "}",
            "disallowed statement expression on tracked type"},
       }) {
    SyntaxGateConfig cfg;
    cfg.allowed_external_calls = {"ext_take_void"};
    EXPECT_THAT(RunGateOn(code, cfg, /*track_cb=*/true).refusals,
                Contains(HasSubstr(why)))
        << code;
  }

  // Finding 3 (flags): allocator zeroing and shifted/bare zero-bit checks.
  {
    std::unique_ptr<clang::ASTUnit> unit = ParseFuse(R"(
      void f(int gfp) {
        void *z0 = kzalloc(16, 0);
        void *z1 = kmalloc(16, (1U << ___GFP_ZERO_BIT) | (1U << ___GFP_NOFAIL_BIT));
        void *z2 = kmalloc(16, 0);
        void *z3 = ERR_PTR(-12);
        void *a = kmalloc(16, ___GFP_ZERO_BIT << 1);
        void *b = kmalloc(16, 1U << (___GFP_ZERO_BIT + 1));
        void *c = kmalloc(16, 2U << ___GFP_ZERO_BIT);
        void *d = kmalloc(16, (1U << ___GFP_ZERO_BIT) << 1);
        void *e = kmalloc(16, ___GFP_ZERO_BIT);
        void *ok = kmalloc(16, gfp | (1UL << ___GFP_ZERO_BIT));
        (void)z0; (void)z1; (void)z2; (void)z3;
        (void)a; (void)b; (void)c; (void)d; (void)e; (void)ok;
      }
    )");
    std::array<clang::ASTContext *, 1> units = {&unit->getASTContext()};
    FuseProgram prog(units, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
    std::vector<std::optional<bool>> results;
    for (const clang::Stmt *s : prog.functions()[0]->stmts) {
      if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
        const clang::FunctionDecl *cf = call->getDirectCallee();
        if (cf != nullptr) {
          results.push_back(
              AllocCallZeroed(call, cf, prog, unit->getASTContext()));
        }
      }
    }
    constexpr size_t kCases = 10;
    ASSERT_EQ(results.size(), kCases);
    EXPECT_EQ(results[0], true);
    EXPECT_EQ(results[1], true);
    EXPECT_EQ(results[2], false);
    EXPECT_EQ(results[3], std::nullopt);
    EXPECT_EQ(results[4], false);
    EXPECT_EQ(results[5], false);
    EXPECT_EQ(results[6], false);
    EXPECT_EQ(results[7], false);
    EXPECT_EQ(results[8], false);
    EXPECT_EQ(results[9], true);
  }

  // Real kernel macro expansions still pass.
  EXPECT_THAT(
      RunGateOn(R"(
        static struct target *kernel_container_of(struct list_head *pos) {
          return ({
            _Static_assert(1, "ok");
            (struct target *)((void *)pos -
                              __builtin_offsetof(struct target, link));
          });
        }
        struct bucket { struct list_head *processing; };
        static struct target *kernel_array_bucket_list(struct bucket *b,
                                                       int i) {
          return ({
            void *__mptr = (void *)(&b->processing[i])->next;
            (struct target *)(__mptr -
                              __builtin_offsetof(struct target, link));
          });
        }
        static struct target *kernel_list_first(struct list_head *h) {
          return ({
            struct list_head *head__ = h;
            struct list_head *pos__ = ({
              do { if (0) __compiletime_assert_err(); } while (0);
              (*(struct list_head *const volatile *)&head__->next);
            });
            pos__ != head__ ? ({
              void *__mptr = (void *)pos__;
              (struct target *)(__mptr -
                                __builtin_offsetof(struct target, link));
            }) : (struct target *)0;
          });
        }
        static struct target *kernel_alloc_hooks_obj(void) {
          return ({
            const size_t __obj_size = size_mul(sizeof(struct target), 1);
            (struct target *)({
              static struct alloc_tag_counters _alloc_tag_cntr = {};
              static struct alloc_tag _alloc_tag = { .x = 1 };
              (void)_alloc_tag_cntr;
              ({
                void *_res;
                if (mem_alloc_profiling_enabled()) {
                  struct alloc_tag *_old;
                  _old = alloc_tag_save(&_alloc_tag);
                  _res = _kzalloc_noprof(__obj_size, 0, ((kmalloc_token_t){}));
                  alloc_tag_restore(&_alloc_tag, _old);
                } else {
                  _res = _kzalloc_noprof(__obj_size, 0, ((kmalloc_token_t){}));
                }
                _res;
              });
            });
          });
        }
        static struct target *kernel_alloc_no_profiling(void) {
          return ({
            void *_res;
            if (mem_alloc_profiling_enabled()) {
              struct alloc_tag *_old;
              _old = (void *)0;
              _res = kzalloc_noprof(sizeof(struct target), 0);
              do {} while (0);
              (void)_old;
            } else {
              _res = kzalloc_noprof(sizeof(struct target), 0);
            }
            _res;
          });
        }
        static void kernel_rw_once(struct file *f, struct target *t) {
          do {
            do {
              extern void __compiletime_assert_in_do(void)
                  __attribute__((__error__("err")));
              if (0) __compiletime_assert_in_do();
            } while (0);
            do { *(void *volatile *)&f->private_data = t; } while (0);
          } while (0);
          struct target *r = ({
            do { if (0) __compiletime_assert_err(); } while (0);
            (*(void *const volatile *)&f->private_data);
          });
          if (r) r->id = 0;
        }
      )")
          .refusals,
      IsEmpty());

  EXPECT_THAT(
      RunGateOn(R"(
        static struct box *old_kernel_container_of(struct target *t) {
          return ({
            _Static_assert(1, "ok");
            (struct box *)((void *)t - __builtin_offsetof(struct box, val));
          });
        }
      )")
          .refusals,
      Contains(HasSubstr("disallowed cast of tracked type to void *")));
  EXPECT_THAT(
      RunGateOn(R"(
        struct bucket { struct list_head *processing; };
        static struct target *old_kernel_array_bucket_list(struct bucket *b,
                                                           int i) {
          return ({
            void *__mptr = (void *)(&b->processing[i])->next;
            (struct target *)((char *)__mptr -
                              __builtin_offsetof(struct target, link));
          });
        }
      )")
          .refusals,
      Contains(HasSubstr("disallowed pointer cast")));
  EXPECT_THAT(
      RunGateOn(R"(
        static struct target *old_kernel_list_first(struct list_head *h) {
          return ({
            struct list_head *head__ = h;
            struct list_head *pos__ = ({
              do { if (0) __compiletime_assert_err(); } while (0);
              (*(struct list_head *const volatile *)&head__->next);
            });
            pos__ != head__ ? ({
              void *__mptr = (void *)pos__;
              (struct target *)((char *)__mptr -
                                __builtin_offsetof(struct target, link));
            }) : (struct target *)0;
          });
        }
      )")
          .refusals,
      Contains(HasSubstr("disallowed pointer cast")));
}

void CheckPositiveGateBranchCases() {
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "target", .track_pointers = true, .track_cb_tables = true},
      {.name = "file", .track_pointers = false, .track_cb_tables = false},
  }};
  std::unique_ptr<clang::ASTUnit> u = ParseFuse(R"(
    struct target_with_cb { struct target val; void (*cb)(struct target *); };
    struct cb_holder { const struct ops_tbl *ops; };
    static void cb_fn(struct target *t) { t->id = 0; }
    static const struct ops_tbl k_t1 = { .cb = cb_fn };
    static const struct ops_tbl *const k_arr_ok[] __attribute__((unused)) = {
      &k_t1
    };
    static void cb_no_read(void *p) { (void)p; }
    static void ok_extra(struct target *a, struct target *b, struct target *c,
                         struct file *f, struct cb_holder *ch,
                         struct list_head *h, int x,
                         const struct ops_tbl **dst,
                         const struct ops_tbl *src) {
      ext_caller(cb_no_read, a);
      (a = b, b = c);
      if ((a = b, a != c)) {}
      if ((a = b, a == c)) {}
      do { *(const struct ops_tbl *volatile *)&ch->ops = &k_t1; } while (0);
      do { *(const struct ops_tbl *volatile *)dst = &k_t1; } while (0);
      do { *(const struct ops_tbl *volatile *)dst = src; } while (0);
      struct target *t_rev = ({
        struct list_head *head__ = h;
        struct list_head *pos__ = head__->next;
        head__ != pos__ ? ({
          void *__mptr = (void *)pos__;
          (struct target *)(__mptr -
                            __builtin_offsetof(struct target, link));
        }) : (struct target *)0;
      });
      struct target *t_add = ({
        const size_t sz = size_add(sizeof(struct target), 0);
        (void)(_Generic(x, int: 1, default: 0));
        (void)__builtin_types_compatible_p(int, int);
        (void)__func__;
        ;
        int u1 = +1;
        int u2 = -1;
        int u3 = ~1;
        int u4 = !0;
        int u5 = __extension__ 1;
        int *ip = &u1;
        int u6 = *ip;
        (void)(u2 + u3 + u4 + u5 + u6);
        (struct target *)({
          void *_res;
          if (mem_alloc_profiling_enabled())
            _res = kzalloc_noprof(sz, 0);
          else
            _res = kzalloc_noprof(sz, 0);
          _res;
        });
      });
      if (t_rev && t_add) {}
      do { *(void *volatile *)&f->private_data = (void *)0; } while (0);
      struct stash_untracked { void *p; } su;
      do { *(void *volatile *)&su.p = (void *)1; } while (0);
      do { *(void *volatile *)&su.p = (void *)0; } while (0);
      k_t1.cb(a);
    }
  )");
  std::array<clang::ASTContext *, 1> units = {&u->getASTContext()};
  FuseProgram prog(units, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
  TrackedTypes types = TrackedTypes::Build(units, roots);
  SyntaxGateConfig cfg;
  cfg.opaque_slots.insert("file.private_data");
  cfg.allow_cb_void_params = true;
  cfg.caller_defs = {"ext_caller"};
  cfg.slots_filled_by["ext_caller 1"] = "ext_call.arg";
  cfg.opaque_slots.insert("ext_call.arg");
  for (const clang::VarDecl *v : prog.variables()) {
    if (v->getName() == "k_t1") {
      cfg.cb_table_vars.insert(v->getCanonicalDecl());
    }
  }
  EXPECT_THAT(RunSyntaxGate(prog, types, cfg).refusals, IsEmpty());
}

void CheckNegativeGateBranchCases() {
  SyntaxGateConfig cfg;
  cfg.allow_offsetof = false;
  cfg.allowed_external_calls = {"ext_take_void"};
  for (const auto &[code, why] :
       std::vector<std::pair<std::string, std::string>>{
           {"size_t f(void) { return __builtin_offsetof(struct target, id); }",
            "OffsetOfExpr"},
           {"void f(struct ops_tbl *o, struct target *t) { o->cb(t); }",
            "indirect call on tracked object"},
           {"struct plain_ops { void (*fn)(int); };"
            "static const struct plain_ops k_t = {};"
            "static const struct plain_ops *mut_a[] = { &k_t };",
            "callback table aliased"},
           {"struct plain_ops { void (*fn)(int); };"
            "static const struct plain_ops k_t = {};"
            "static const void *const vp_a[] = { &k_t };",
            "callback table aliased"},
           {"struct plain_ops { void (*fn)(int); };"
            "static const struct plain_ops k_t = {};"
            "static struct plain_ops *const nc_a[] = { &k_t };",
            "callback table aliased"},
           {"struct plain_ops { void (*fn)(int); };"
            "static const struct plain_ops k_t = {};"
            "static const unsigned long ul_a[] = { (unsigned long)&k_t };",
            "callback table aliased"},
           {"struct sb { void *p; };"
            "void f1(struct sb *b, struct target *t) { b->p = t; }"
            "void f2(struct sb *b) { ext_take_void(b->p); }",
            "raw void * use of opaque slot sb.p"},
           {"struct target **f(struct file *f) {"
            "  return ({ (*(void *const volatile *)&f->private_data); });"
            "}",
            "unverified void * cast to tracked type"},
           {"static void *g_bad = (void *)((struct target *)0);",
            "disallowed cast of tracked type to void *"},
           {"static int g_v2t = ((struct target *)((void *)1)) != 0;",
            "unverified void * cast to tracked type"},
           {"void f(struct target *a, struct target *b) {"
            "  (a = b, a + 1);"
            "}",
            "disallowed binary operator"},
           {"void f(struct target *a, struct target *b) {"
            "  (a = b, *a);"
            "}",
            "disallowed binary operator"},
           {"void f(struct target *a, struct target *b) {"
            "  (a == b, a = b);"
            "}",
            "disallowed binary operator"},
           {"void f(struct target *a, struct target *b) {"
            "  struct target s1 = {}, s2 = {};"
            "  (s1 = s2, a = b);"
            "}",
            "disallowed binary operator"},
           {"void f(struct target *a, struct target *b, const struct ops_tbl *o) {"
            "  const struct ops_tbl *o2 = 0;"
            "  (o2 = o, a = b);"
            "}",
            "disallowed binary operator"},
           {"void f(struct target *a) {"
            "  if (((struct { struct target *t; }){ a }).t) {}"
            "}",
            "unsupported C form CompoundLiteralExpr"},
           {"void f(struct target *t) {"
            "  (&ext_get_target()->rb)->__rb_parent_color ="
            "      (unsigned long)(&t->rb);"
            "}",
            "unverified external call ext_get_target"},
       }) {
    std::unique_ptr<clang::ASTUnit> u = ParseFuse(code);
    std::array<clang::ASTContext *, 1> units = {&u->getASTContext()};
    std::array<RootTypeSpec, 2> roots = {{
        {.name = "target", .track_pointers = true, .track_cb_tables = true},
        {.name = "file", .track_pointers = false, .track_cb_tables = false},
    }};
    FuseProgram prog(units, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
    TrackedTypes types = TrackedTypes::Build(units, roots);
    SyntaxGateConfig c = cfg;
    c.opaque_slots.insert("file.private_data");
    for (const clang::VarDecl *v : prog.variables()) {
      if (v->getName() == "k_t") {
        c.cb_table_vars.insert(v->getCanonicalDecl());
      }
    }
    EXPECT_THAT(RunSyntaxGate(prog, types, c).refusals,
                Contains(HasSubstr(why)))
        << code;
  }
}

// What AllocCallZeroed says of a call, as a word.
std::string_view ZeroedText(std::optional<bool> zeroed) {
  if (!zeroed.has_value()) {
    return "none";
  }
  return *zeroed ? "zeroed" : "nonzero";
}

void CheckMatcherEdgeBranchCases() {
  std::unique_ptr<clang::ASTUnit> u = ParseFuse(R"(
    void *kcalloc(size_t n, size_t s, int gfp);
    static void *local_helper(void) { return 0; }
    static void cb_e(struct target *t) { t->id = 0; }
    static const struct ops_tbl k_e = { .cb = cb_e };
    void edges(struct file *f, struct target *t, struct list_head *h,
               struct list_head *h2, const struct ops_tbl **dst,
               const struct ops_tbl ***dst_pp,
               const struct ops_tbl *volatile *vdst,
               void *vp, void *volatile *vpp, void ***vppp, int x) {
      int local_i = 0;
      int *local_ip = &local_i;
      void *(*ind_fn)(void) = 0;
      const struct ops_tbl *op_p = &k_e;
      { ++x; }
      ({
        extern void plain_fn(void);
        (void)plain_fn;
        (struct box *)((char *)t - __builtin_offsetof(struct box, val));
      });
      ({
        typedef int t_loc;
        (void)sizeof(t_loc);
        (struct box *)((char *)t - __builtin_offsetof(struct box, val));
      });
      ({
        int c_var __attribute__((cleanup(clean_u))) = 0;
        (void)c_var;
        (struct box *)((char *)t - __builtin_offsetof(struct box, val));
      });
      ({
        static int bad_st = 0;
        (void)bad_st;
        kzalloc(sizeof(struct target), 0);
      });
      ({
        ++x;
        (struct box *)((char *)t - __builtin_offsetof(struct box, val));
      });
      ({
        (void)(1, 2);
        (struct box *)((char *)t - __builtin_offsetof(struct box, val));
      });
      ({
        __builtin_memcpy(vp, vp, 1);
        (struct box *)((char *)t - __builtin_offsetof(struct box, val));
      });
      ({ int k = 0; (struct box *)((char *)(long)k - 0); });
      ({ (*(vpp + 0)); });
      ({ (*(void **)&f->private_data); });
      ({ (*(void *volatile *)vp); });
      ({ (*(void *volatile *)(*vppp)); });
      ({ (*(int *volatile *)&f->private_data); });
      ({ (*(int *volatile *)&t->id); });
      ({ (*(void *const volatile *)&f->private_data); });
      ({
        h != h2 ? ({ void *p = (void *)h; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *a = h;
        struct list_head *b = h;
        struct list_head *c = a->next;
        c != a ? ({ void *p = (void *)c; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *a = h, *b = h;
        a != b ? ({ void *p = (void *)a; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *a;
        a != h ? ({ void *p = (void *)a; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *pos__ = h->prev;
        pos__ != h ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *pos__ = ({ h->next; });
        pos__ != h ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *head__ = h;
        struct list_head *pos__ = ({ (*(struct list_head *const volatile *)&head__->prev); });
        pos__ != head__ ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *head__ = h;
        struct list_head *pos__ = h2->next;
        pos__ != h2 ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *pos__ = h->next;
        pos__ != h2 ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *pos__ = h->next;
        h2 != pos__ ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *pos__ = h->next;
        h != h2 ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *pos__ = h->next;
        pos__ == h ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *pos__ = h->next;
        pos__ != h ? ({ void *p = (void *)h; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({
        struct list_head *head__ = (ext_list_leak(t));
        struct list_head *pos__ = head__->next;
        pos__ != head__ ? ({ void *p = (void *)pos__; (struct target *)((char *)p - __builtin_offsetof(struct target, link)); }) : (struct target *)0;
      });
      ({ void *a = 0, *b = 0; (void)b; a; });
      ({ ind_fn(); });
      ({ __builtin_memcpy(vp, vp, 1); });
      ({ __builtin_assume_aligned(kzalloc(8, 0), 8, ext_leak_target(t)); });
      ({ __builtin_assume_aligned(kzalloc(8, 0), 8, (size_t)t); });
      ({ kzalloc(ext_leak_target(t), 0); });
      ({ kmalloc_t(t, 0); });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          _res = kzalloc(8, 0);
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          local_i = 1;
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          *local_ip = 1;
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          local_ip = (int *)0;
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          static struct alloc_tag *st_tag = 0;
          st_tag = (void *)0;
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          struct alloc_tag *at = 0;
          at = (struct alloc_tag *)vp;
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          struct alloc_tag *at = 0;
          at = (struct alloc_tag *)local_helper();
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          struct alloc_tag *at = 0;
          at = (struct alloc_tag *)ext_ret_ptr();
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          struct alloc_tag *at = 0;
          at = alloc_tag_save((struct alloc_tag *)ext_ret_ptr());
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          struct alloc_tag *at = 0;
          at = (struct alloc_tag *)ind_fn();
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          local_i + 1;
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (ext_leak_target(t)) {
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        if (1) {}
        _res;
      });
      ({
        void *_res;
        ext_take_target(t);
        if (mem_alloc_profiling_enabled()) {
          _res = kzalloc(8, 0);
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          (void)0;
        } else {
          _res = kzalloc(8, 0);
        }
        _res;
      });
      ({
        void *_res;
        if (mem_alloc_profiling_enabled()) {
          _res = kzalloc(8, 0);
        } else {
          (void)0;
        }
        _res;
      });
      ({
        void *_res;
        _res;
      });
      do { *(volatile int *)&t->id = 1; } while (0);
      do { *(const struct ops_tbl *volatile *)&op_p = &k_e; } while (0);
      do { *(const struct ops_tbl *volatile *)&(*dst) = &k_e; } while (0);
      do { *(const struct ops_tbl *volatile *)(*dst_pp) = &k_e; } while (0);
      do { *(const struct ops_tbl *volatile *)(dst + 0) = &k_e; } while (0);
      do { *(vdst + 0) = &k_e; } while (0);
      do { *(const struct ops_tbl **)dst = &k_e; } while (0);
      do { *dst = &k_e; } while (0);
      do { (__extension__ op_p) = &k_e; } while (0);
      do { op_p = &k_e; } while (0);
      do { *(const struct ops_tbl *volatile *)dst = &k_e; } while (x);
      do {
        *(const struct ops_tbl *volatile *)dst = &k_e;
        *(const struct ops_tbl *volatile *)dst = &k_e;
      } while (0);
      void *c1 = kcalloc(2, 8, 0);
      void *c3 = kmalloc_array(2, 8, 1U << ___GFP_ZERO_BIT);
      void *c4 = kmalloc_array_short(2, 8);
      void *c5 = kmalloc_badflag(8, vp);
      int c6 = kzalloc_int(8, 0);
      void *c7 = kmalloc(8, x << ___GFP_ZERO_BIT);
      void *c8 = kmalloc(8, 1U << 3);
      (void)c1; (void)c3; (void)c4;
      (void)c5; (void)c6; (void)c7; (void)c8;
      ;
    }
  )");
  std::array<clang::ASTContext *, 1> units = {&u->getASTContext()};
  std::array<RootTypeSpec, 2> roots = {{
      {.name = "target", .track_pointers = true, .track_cb_tables = true},
      {.name = "file", .track_pointers = false, .track_cb_tables = false},
  }};
  FuseProgram prog(units, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
  TrackedTypes types = TrackedTypes::Build(units, roots);
  SyntaxGateConfig ecfg;
  EXPECT_THAT(RunSyntaxGate(prog, types, ecfg).refusals,
              ElementsAre("fs/fuse/test.c:edges: disallowed address-of on "
                          "tracked object:75"));
  const clang::ASTContext &ctx = u->getASTContext();
  std::vector<bool> got_co;
  std::vector<bool> got_list;
  std::vector<bool> got_alloc;
  std::vector<bool> got_wo;
  std::vector<std::string> got_calls;
  for (const clang::Stmt *s : prog.functions()[2]->stmts) {
    if (const auto *se = llvm::dyn_cast<clang::StmtExpr>(s)) {
      got_co.push_back(CanonicalContainerOf(se, ctx).has_value());
      got_list.push_back(IsListFirstEntryOrNull(se, ctx).has_value());
      got_alloc.push_back(
          AllocStmtExprZeroed(se, prog, types, ctx).has_value());
    } else if (const auto *ds = llvm::dyn_cast<clang::DoStmt>(s)) {
      got_wo.push_back(WriteOnceConstCbTableCast(ds, types, ctx) != nullptr);
    } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
      if (const clang::FunctionDecl *cf = call->getDirectCallee();
          cf != nullptr) {
        std::optional<bool> z = AllocCallZeroed(call, cf, prog, ctx);
        got_calls.push_back(absl::StrCat(NameOf(cf), " ", ZeroedText(z)));
      }
    } else if (llvm::isa<clang::NullStmt>(s)) {
      EXPECT_EQ(WriteOnceConstCbTableCast(s, types, ctx), nullptr);
    }
  }
  EXPECT_EQ(got_list, std::vector<bool>(70, false));
  EXPECT_EQ(got_wo, (std::vector<bool>{false, true, false, false, false, false,
                                       false, false, false, false, false,
                                       false}));
  EXPECT_EQ(got_co, (std::vector<bool>{
                        false, false, false, false, false, false, false, false,
                        false, false, false, false, false, false, false, false,
                        true,  false, true,  false, true,  false, true,  false,
                        true,  false, false, true,  false, false, true,  false,
                        true,  false, true,  false, true,  false, true,  false,
                        true,  false, true,  false, true,  false, false, false,
                        false, false, false, false, false, false, false, false,
                        false, false, false, false, false, false, false, false,
                        false, false, false, false, false, false}));
  EXPECT_EQ(got_alloc, (std::vector<bool>{
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false, false,
                           false, false, false, false, false, false,
                           true,  false, false, true,  false, false, false,
                           false}));
  EXPECT_THAT(got_calls,
              ElementsAre(
                  "kzalloc zeroed", "__builtin_memcpy none",
                  "ext_list_leak none", "__builtin_memcpy none",
                  "__builtin_assume_aligned none", "kzalloc zeroed",
                  "ext_leak_target none", "__builtin_assume_aligned none",
                  "kzalloc zeroed", "kzalloc zeroed", "ext_leak_target none",
                  "kmalloc_t nonzero", "mem_alloc_profiling_enabled none",
                  "kzalloc zeroed", "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "kzalloc zeroed",
                  "kzalloc zeroed", "mem_alloc_profiling_enabled none",
                  "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "kzalloc zeroed",
                  "kzalloc zeroed", "mem_alloc_profiling_enabled none",
                  "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "kzalloc zeroed",
                  "kzalloc zeroed", "mem_alloc_profiling_enabled none",
                  "local_helper none", "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "ext_ret_ptr none",
                  "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "alloc_tag_save none",
                  "ext_ret_ptr none", "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "kzalloc zeroed",
                  "kzalloc zeroed", "mem_alloc_profiling_enabled none",
                  "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "kzalloc zeroed",
                  "ext_leak_target none", "kzalloc zeroed", "kzalloc zeroed",
                  "mem_alloc_profiling_enabled none", "kzalloc zeroed",
                  "kzalloc zeroed", "ext_take_target none",
                  "mem_alloc_profiling_enabled none", "kzalloc zeroed",
                  "kzalloc zeroed", "mem_alloc_profiling_enabled none",
                  "kzalloc zeroed", "mem_alloc_profiling_enabled none",
                  "kzalloc zeroed", "kcalloc zeroed", "kmalloc_array zeroed",
                  "kmalloc_array_short nonzero", "kmalloc_badflag none",
                  "kzalloc_int none", "kmalloc nonzero", "kmalloc nonzero"));
}

void CheckTwoArgKcallocIsNoAllocator() {
  // 2-arg kcalloc declaration (too few args for kcalloc).
  std::unique_ptr<clang::ASTUnit> ku = ParseFuse(
      "void *kcalloc(size_t n, size_t s);"
      "void kc(void) { void *p = kcalloc(2, 8); (void)p; }");
  std::array<clang::ASTContext *, 1> kunits = {&ku->getASTContext()};
  FuseProgram kprog(kunits, "/src", FuseProgram::kFuseFiles,
                   /*known=*/std::nullopt);
  for (const clang::Stmt *s : kprog.functions()[0]->stmts) {
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
      EXPECT_EQ(AllocCallZeroed(call, call->getDirectCallee(), kprog,
                                ku->getASTContext()),
                std::nullopt);
    }
  }
}

TEST(SyntaxGateTest, CoversMendBranchesAndEdgeCases) {
  CheckPositiveGateBranchCases();
  CheckNegativeGateBranchCases();
  CheckMatcherEdgeBranchCases();
  CheckTwoArgKcallocIsNoAllocator();
  EXPECT_THAT(
      RunGateOn(R"(
        static struct target *old_t_rev(struct list_head *h) {
          return ({
            struct list_head *head__ = h;
            struct list_head *pos__ = head__->next;
            head__ != pos__ ? ({
              void *__mptr = (void *)pos__;
              (struct target *)((char *)__mptr -
                                __builtin_offsetof(struct target, link));
            }) : (struct target *)0;
          });
        }
      )")
          .refusals,
      Contains(HasSubstr("disallowed pointer cast")));
}

// What a refusal says after `FILE:FUNCTION: `.
std::string ReasonOf(const std::string &refusal) {
  size_t end = refusal.find(": ");
  return end == std::string::npos ? "" : refusal.substr(end + 2);
}

// Whole list of refusals. The reason text is still to be written, so each
// refusal is checked for file, function and node, the node in the reason
// alone. Provisional: every word of the reason after FILE:FUNC.
void ExpectWholeRefusalsName(const SyntaxGateResult &got, std::string_view file,
                             std::string_view func, std::string_view node) {
  std::string listed;
  for (const std::string &r : got.refusals) {
    absl::StrAppend(&listed, r, "\n");
  }
  EXPECT_THAT(got.refusals,
              ElementsAre(AllOf(HasSubstr(file), HasSubstr(func),
                                ResultOf(ReasonOf, HasSubstr(node)))))
      << listed;
}

struct GateDefect {
  std::string_view name;
  std::string_view code;
  std::string_view file;
  std::string_view func;
  std::string_view node;
  bool file_roots = false;
  bool wpc_slot = false;
  bool tracked_alloc_tag = false;
  bool track_cb = false;
  // Functions of others call back, and the list_ helpers are trusted.
  bool callers = false;
};

void PrintTo(const GateDefect &d, std::ostream *absl_nonnull os) {
  *os << d.name;
}

SyntaxGateConfig GateCfg(bool file_roots, bool wpc_slot) {
  SyntaxGateConfig cfg;
  cfg.sized_slots = {"arg.value"};
  cfg.structs_that_tell = {"told"};
  cfg.cleanups = {"__free_fput file"};
  cfg.slots_filled_by = {{"ext_fill 1", "wpc_like.priv"}};
  cfg.slot_types_of_others = {"file.private_data dev_of_others"};
  if (file_roots) {
    cfg.allow_typed_external_roots = 2U;
  }
  if (wpc_slot) {
    cfg.opaque_slots.insert("wpc.priv");
  }
  return cfg;
}

SyntaxGateConfig DefectCfg(const GateDefect &d) {
  SyntaxGateConfig cfg = GateCfg(d.file_roots, d.wpc_slot);
  if (d.callers) {
    cfg.allow_cb_void_params = true;
    cfg.caller_defs = {"ext_caller"};
    cfg.slots_filled_by["ext_caller 1"] = "ext_call.arg";
    cfg.opaque_slots.insert("ext_call.arg");
  }
  return cfg;
}

class GateDefectTest : public ::testing::TestWithParam<GateDefect> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(GateDefectTest, NamesFileFunctionAndNode) {
  const GateDefect &d = GetParam();
  std::string preamble =
      d.tracked_alloc_tag ? TrackedAllocTagPreamble() : std::string(kBaseTypes);
  ExpectWholeRefusalsName(
      RunGateOn(d.code, DefectCfg(d), d.track_cb, preamble),
      d.file, d.func, d.node);
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, GateDefectTest,
    ::testing::Values(
        // 210-1a: tracked pointer cast hidden in alloc_hooks.
        // Node: CStyleCastExpr `(struct alloc_tag *)ff`.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1a_TrackedCastHiddenInAllocTagRestore",
                   R"(
        struct target *p1_alloc_tag_arg(struct target *ff) {
          return ({
            alloc_tag_restore((struct alloc_tag *)ff, (struct alloc_tag *)0);
            kzalloc_noprof(sizeof(*ff), 0);
          });
        }
      )",
                   "fs/fuse/test.c", "p1_alloc_tag_arg", "alloc_tag_restore"},
        // 210-1a: size_mul casts tracked pointer to size_t.
        // Node: CallExpr size_mul.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1a_SizeMulCastsTrackedPointerToSizeT",
                   R"(
        struct target *p1_length_arg(struct target *ff) {
          return ({
            const size_t n = size_mul((size_t)ff, sizeof(*ff));
            kzalloc_noprof(n, 0);
          });
        }
      )",
                   "fs/fuse/test.c", "p1_length_arg", "size_mul"},
        // 210-1a: compound literal hides tracked pointer.
        // Node: MemberExpr val.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1a_CompoundLiteralHidesTrackedPointer",
                   R"(
        struct box *p1_compound_lit(struct target *ff) {
          return ({
            struct target *alias = ((struct { struct target *t; }){ .t = ff }).t;
            (struct box *)((char *)alias - __builtin_offsetof(struct box, val));
          });
        }
      )",
                   "fs/fuse/test.c", "p1_compound_lit",
                   "CompoundLiteralExpr on tracked object:65 (struct { struct "
                   "target *t; }){ .t = ff }"},
        // 210-1a: record copy inside container_of.
        // Node: MemberExpr val.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1a_RecordCopyInsideContainerOf",
                   R"(
        struct box *p1_record_copy(struct target *ff) {
          return ({
            struct target copy = *ff;
            (struct box *)((char *)ff - __builtin_offsetof(struct box, val));
          });
        }
      )",
                   "fs/fuse/test.c", "p1_record_copy",
                   "whole-record copy of tracked type:65 *ff"},
        // 210-1a: list subscript index casts tracked pointer.
        // Node: MemberExpr processing.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1a_ListSubscriptIndexCastsTrackedPointer",
                   R"(
        struct bucket { struct list_head processing[4]; };
        struct target *p1_list_sub_idx(struct bucket *b, struct target *ff) {
          return ({
            void *__mptr = (void *)(&b->processing[(unsigned long)ff])->next;
            (struct target *)((char *)__mptr - __builtin_offsetof(struct target, link));
          });
        }
      )",
                   "fs/fuse/test.c", "p1_list_sub_idx",
                   "disallowed cast kind on tracked type:66 (unsigned long)ff"},
        // 210-1a: __error__ attribute call hidden in write_once.
        // Node: CallExpr fuse_err_fn.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1a_ErrorAttrCallHiddenInWriteOnce",
                   R"(
        static void fuse_err_fn(void) __attribute__((__error__("err"))) {}
        void p1_err_attr_write_once(struct file *f, struct target *ff) {
          do {
            fuse_err_fn();
            *(void *volatile *)&f->private_data = ff;
          } while (0);
        }
      )",
                   "fs/fuse/test.c", "p1_err_attr_write_once", "fuse_err_fn"},
        // 210-1b: fs/fuse record `struct alloc_tag` known by bare name.
        // Node: DeclStmt `static struct alloc_tag s`.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1b_TrackedAllocTagKnownByBareName",
                   R"(
        struct target *p1b_tracked_record(void) {
          return ({
            (struct target *)({
              static struct alloc_tag_counters _alloc_tag_cntr = {};
              static struct alloc_tag s;
              (void)_alloc_tag_cntr;
              (void)s;
              ({
                void *_res;
                if (mem_alloc_profiling_enabled()) {
                  _res = kzalloc_noprof(sizeof(struct target), 0);
                } else {
                  _res = kzalloc_noprof(sizeof(struct target), 0);
                }
                _res;
              });
            });
          });
        }
      )",
                   "fs/fuse/test.c", "p1b_tracked_record",
                   "disallowed statement expression on tracked type:64",
                   /*file_roots=*/false, /*wpc_slot=*/false,
                   /*tracked_alloc_tag=*/true},
        // 210-1b: alloc_tag_save takes tracked pointer by bare name.
        // Node: CallExpr alloc_tag_save.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1b_AllocTagSaveTakesTrackedPointerByBareName",
                   R"(
        void p1b_saved_tag(struct target *ff) {
          alloc_tag_save(ff);
        }
      )",
                   "fs/fuse/test.c", "p1b_saved_tag", "alloc_tag_save",
                   /*file_roots=*/false, /*wpc_slot=*/false,
                   /*tracked_alloc_tag=*/true},
        // 210-1b: size_mul takes tracked pointer by bare name.
        // Node: CallExpr size_mul.
        // Provisional: the reason words; file, function and node stay.
        GateDefect{"Fixture210_1b_SizeMulTakesTrackedPointerByBareName",
                   R"(
        void p1b_multiplied(struct target *ff) {
          size_mul(ff);
        }
      )",
                   "fs/fuse/test.c", "p1b_multiplied", "size_mul",
                   /*file_roots=*/false, /*wpc_slot=*/false,
                   /*tracked_alloc_tag=*/true}),
    [](const ::testing::TestParamInfo<GateDefect> &param) {
      return std::string(param.param.name);
    });

// An idiom excuses one node from one rule. Each row hides another node in the
// idiom, or widens what the excuse is for, and is refused for that node.
// No proof: what Clang makes of C has no model to prove against. None tried.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    HiddenInIdiom, GateDefectTest,
    ::testing::Values(
        // Only the outer cast of container_of is excused.
        GateDefect{"ContainerOfSecondCast",
                   R"(
        struct target *two_casts(struct list_head *pos, void *vp) {
          return ({
            struct target *other = (struct target *)vp;
            void *__mptr = (void *)(pos);
            (struct target *)(__mptr - __builtin_offsetof(struct target, link));
          });
        }
      )",
                   "fs/fuse/test.c", "two_casts",
                   "unverified void * cast to tracked type:65 (struct target *)vp"},
        // The same type twice: the inner cast is another node.
        GateDefect{"ContainerOfCastInPointer",
                   R"(
        struct target *cast_inside(void *vp) {
          return (struct target *)((void *)(&((struct target *)vp)->link) -
                                   __builtin_offsetof(struct target, link));
        }
      )",
                   "fs/fuse/test.c", "cast_inside",
                   "unverified void * cast to tracked type:64 (struct target *)vp"},
        // rb and rb2 have one type: the offset is of the other.
        GateDefect{"ContainerOfOtherMember",
                   R"(
        struct target *other_member(struct target *t) {
          return (struct target *)((void *)(&t->rb) -
                                   __builtin_offsetof(struct target, rb2));
        }
      )",
                   "fs/fuse/test.c", "other_member",
                   "unverified void * cast to tracked type:64 (struct target *)("},
        // The member is of an object that has no target around it.
        GateDefect{"ContainerOfOtherRecord",
                   R"(
        struct stranger { long a; struct list_head l; };
        struct target *other_record(struct stranger *o) {
          return (struct target *)((void *)(&o->l) -
                                   __builtin_offsetof(struct target, link));
        }
      )",
                   "fs/fuse/test.c", "other_record",
                   "unverified void * cast to tracked type:65 (struct target *)("},
        // Half of a pointer is not the pointer.
        GateDefect{"ContainerOfCutPointer",
                   R"(
        struct target *cut_pointer(struct list_head *pos) {
          return ({
            void *__mptr = (void *)(unsigned long)(unsigned int)(unsigned long)pos;
            (struct target *)(__mptr - __builtin_offsetof(struct target, link));
          });
        }
      )",
                   "fs/fuse/test.c", "cut_pointer",
                   "disallowed statement expression on tracked type:64"},
        // Assembly is an assignment too.
        GateDefect{"ContainerOfAssemblyMovesPointer",
                   R"(
        struct target *asm_moves(struct list_head *pos) {
          return ({
            void *__mptr = (void *)pos;
            int zero = ({ asm volatile("" : "+r"(__mptr)); 0; });
            (struct target *)(__mptr - __builtin_offsetof(struct target, link));
          });
        }
      )",
                   "fs/fuse/test.c", "asm_moves",
                   "disallowed statement expression on tracked type:64"},
        // An atomic builtin is neither a call nor an assignment.
        GateDefect{"ContainerOfAtomicMovesPointer",
                   R"(
        struct target *atomic_moves(struct list_head *pos, void *vp) {
          return ({
            void *__mptr = (void *)pos;
            void *was = __atomic_exchange_n(&__mptr, vp, 0);
            (struct target *)(__mptr - __builtin_offsetof(struct target, link));
          });
        }
      )",
                   "fs/fuse/test.c", "atomic_moves",
                   "disallowed statement expression on tracked type:64"},
        // A jump is no part of a value.
        GateDefect{"ContainerOfLeavesTheFunction",
                   R"(
        struct target *leaves(struct list_head *pos, int x) {
          return ({
            int zero = ({ if (x) return 0; 0; });
            void *__mptr = (void *)pos;
            (struct target *)(__mptr - __builtin_offsetof(struct target, link));
          });
        }
      )",
                   "fs/fuse/test.c", "leaves",
                   "disallowed statement expression on tracked type:64"},
        // A block that is no idiom, inside one that is.
        GateDefect{"ContainerOfInnerStmtExpr",
                   R"(
        struct target *inner_block(struct list_head *pos, struct target *t) {
          return ({
            void *__mptr = (void *)pos;
            struct target *other = ({ t; });
            (struct target *)(__mptr - __builtin_offsetof(struct target, link));
          });
        }
      )",
                   "fs/fuse/test.c", "inner_block",
                   "disallowed statement expression on tracked type:66"},
        // Not each builtin is without an effect.
        GateDefect{"AllocCopiesBytes",
                   R"(
        struct target *alloc_copies(char *dst, char *src) {
          return ({
            __builtin_memcpy(dst, src, 8);
            kzalloc(sizeof(struct target), 0);
          });
        }
      )",
                   "fs/fuse/test.c", "alloc_copies",
                   "unverified void * cast to tracked type:64"},
        // What assembly gives is not the new object.
        GateDefect{"AllocAssemblyMovesPointer",
                   R"(
        struct target *alloc_asm(void) {
          return ({
            void *p = kzalloc(sizeof(struct target), 0);
            asm volatile("" : "+r"(p));
            p;
          });
        }
      )",
                   "fs/fuse/test.c", "alloc_asm",
                   "unverified void * cast to tracked type:64"},
        // The slot written may have its address taken, the value not.
        GateDefect{"WriteOnceStoresSlotAddress",
                   R"(
        void stores_address(struct file *f) {
          do {
            *(void *volatile *)&f->private_data = &f->private_data;
          } while (0);
        }
      )",
                   "fs/fuse/test.c", "stores_address",
                   "stores address of member file.private_data:65"},
        // Assembly beside the store.
        GateDefect{"WriteOnceAssembly",
                   R"(
        void write_asm(struct file *f, struct target *t) {
          do {
            asm volatile("" : : : "memory");
            *(void *volatile *)&f->private_data = t;
          } while (0);
        }
      )",
                   "fs/fuse/test.c", "write_asm",
                   "foreign effect inside WRITE_ONCE:65"},
        // Who takes this for one value misses the assignment.
        GateDefect{"ContainerOfAssigns",
                   R"(
        struct target *assigns(struct list_head *pos, struct list_head *q) {
          return (struct target *)((void *)(pos = q) -
                                   __builtin_offsetof(struct target, link));
        }
      )",
                   "fs/fuse/test.c", "assigns",
                   "unverified void * cast to tracked type:64 (struct target *)("},
        // A list head by itself is in no target.
        GateDefect{"ContainerOfVariable",
                   R"(
        struct target *of_variable(void) {
          struct list_head l;
          return (struct target *)((void *)(&l) -
                                   __builtin_offsetof(struct target, link));
        }
      )",
                   "fs/fuse/test.c", "of_variable",
                   "unverified void * cast to tracked type:65 (struct target *)("},
        // compiletime_assert calls nothing: its condition is constant.
        GateDefect{"WriteOnceAssertThatRuns",
                   R"(
        void assert_runs(struct file *f, struct target *t, int x) {
          do {
            if (x) __compiletime_assert_err();
            *(void *volatile *)&f->private_data = t;
          } while (0);
        }
      )",
                   "fs/fuse/test.c", "assert_runs",
                   "foreign effect inside WRITE_ONCE:65 __compiletime_assert_err()"},
        // Two calls may give two objects.
        GateDefect{"RbNodeOfTwoCalls",
                   R"(
        static struct target *pick(struct target *t) { return t; }
        void rb_calls(struct target *t) {
          (&pick(t)->rb)->__rb_parent_color = (unsigned long)(&pick(t)->rb);
        }
      )",
                   "fs/fuse/test.c", "rb_calls",
                   "casts address of member target.rb:65"},
        // The last statement of a block in an expression is its value.
        GateDefect{"RbNodeValueOfBlock",
                   R"(
        void rb_block(struct target *t, unsigned long *out) {
          *out = ({
            ;
            (&t->rb)->__rb_parent_color = (unsigned long)(&t->rb);
          });
        }
      )",
                   "fs/fuse/test.c", "rb_block",
                   "casts address of member target.rb:66"},
        // A second address of the slot, in the same READ_ONCE.
        GateDefect{"ReadOnceKeepsSlotAddress",
                   R"(
        int fills_it(struct file *f, struct target *t) {
          f->private_data = t;
          return 0;
        }
        int keeps_address(struct file *f) {
          struct target *t = ({
            void **leak = &f->private_data;
            (*(void *const volatile *)&f->private_data);
          });
          return t ? t->id : 0;
        }
      )",
                   "fs/fuse/test.c", "keeps_address",
                   "takes address of opaque slot file.private_data:69"},
        // Only a name that is not evaluated is excused, not a value.
        GateDefect{"ReadOnceRawValueBeside",
                   R"(
        int fills_it(struct file *f, struct target *t) {
          f->private_data = t;
          return 0;
        }
        int raw_beside(struct file *f) {
          struct target *t = ({
            char *leak = (char *)f->private_data;
            (*(void *const volatile *)&f->private_data);
          });
          return t ? t->id : 0;
        }
      )",
                   "fs/fuse/test.c", "raw_beside",
                   "raw void * use of opaque slot file.private_data:69"},
        // One field, two objects: that is a link, not RB_CLEAR_NODE.
        GateDefect{"RbNodeOfAnother",
                   R"(
        void rb_other(struct target *a, struct target *b) {
          (&a->rb)->__rb_parent_color = (unsigned long)(&b->rb);
        }
      )",
                   "fs/fuse/test.c", "rb_other",
                   "casts address of member target.rb:64"},
        // The address of another member, in what names the object.
        GateDefect{"RbNodeAddressInBase",
                   R"(
        void rb_inner(struct target *t) {
          (&((unsigned long)&t->rb2 ? t : (struct target *)0)->rb)
              ->__rb_parent_color = (unsigned long)
              (&((unsigned long)&t->rb2 ? t : (struct target *)0)->rb);
        }
      )",
                   "fs/fuse/test.c", "rb_inner",
                   "casts address of member target.rb2:64"},
        // The value of the assignment is an address as a number.
        GateDefect{"RbNodeValueKept",
                   R"(
        void rb_value(struct target *t, unsigned long *out) {
          *out = ((&t->rb)->__rb_parent_color = (unsigned long)(&t->rb));
        }
      )",
                   "fs/fuse/test.c", "rb_value",
                   "casts address of member target.rb:64"},
        // The volatile cast of WRITE_ONCE adds volatile, and changes no type.
        GateDefect{"OpsWriteOnceIntoOtherField",
                   R"(
        static void cb(struct target *t) { t->id = 0; }
        static const struct ops_tbl k_ops = { .cb = cb };
        void ops_pun(struct target *t) {
          do {
            *(const struct ops_tbl *volatile *)&t->raw_tag = &k_ops;
          } while (0);
        }
      )",
                   "fs/fuse/test.c", "ops_pun",
                   "volatile cast on tracked type:67",
                   /*file_roots=*/false, /*wpc_slot=*/false,
                   /*tracked_alloc_tag=*/false, /*track_cb=*/true},
        // The body of a tracepoint is code as any other.
        GateDefect{"TraceHelperHandsOut",
                   R"(
        #define TRACE_EVENT(n, p, b) static inline void trace_##n(p) { b }
        TRACE_EVENT(leaks, const struct target *t, ext_take_void((void *)t);)
      )",
                   "fs/fuse/test.c", "trace_leaks",
                   "ext_take_void"}),
    [](const ::testing::TestParamInfo<GateDefect> &param) {
      return std::string(param.param.name);
    });

// 210-4: a field is followed however it is named and wherever its address goes.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    PathOfAField, GateDefectTest,
    ::testing::Values(
        // 210-4a: nested field address in a global initializer.
        // Node: MemberExpr s.x.
        GateDefect{"Fixture210_4a_NestedFieldAddressInGlobalInit",
                   R"(
        struct sub_i { int x; };
        struct has_sub_arr { struct target t; struct sub_i s; int arr[4]; };
        static int *g_nested = &((struct has_sub_arr *)0)->s.x;
      )",
                   "fs/fuse/test.c", "g_nested", "s.x"},
        // 210-4b: global opaque-slot initializer skips slot checks.
        // Node: InitListExpr `.priv = &g_x`.
        GateDefect{"Fixture210_4b_GlobalOpaqueSlotInitSkipped",
                   R"(
        static int g_x;
        static struct wpc g_wpc = { .priv = &g_x };
        int read_wpc(struct wpc *w) {
          struct target *t = w->priv;
          return t ? t->id : 0;
        }
      )",
                   "fs/fuse/test.c", "g_wpc", "priv", /*file_roots=*/false,
                   /*wpc_slot=*/true},
        // 210-4c: `&x->f` assigned into a void *.
        // Node: assignment `p = &ff->id`.
        GateDefect{"Fixture210_4c_FieldAddressAssignedToVoidPointer",
                   R"(
        void byte_copy_assign(struct target *ff, void *dst) {
          void *p = 0;
          p = &ff->id;
          __builtin_memcpy(dst, p, sizeof(*ff));
        }
      )",
                   "fs/fuse/test.c", "byte_copy_assign", "id"},
        // 210-4a: array decay in a global initializer.
        // Node: MemberExpr arr.
        GateDefect{"Fixture210_4a_ArrayDecayInGlobalInit",
                   R"(
        struct sub_i { int x; };
        struct has_sub_arr { struct target t; struct sub_i s; int arr[4]; };
        static int *g_decay = ((struct has_sub_arr *)0)->arr;
      )",
                   "fs/fuse/test.c", "g_decay", "arr"},
        // 210-4a: array element address in a global initializer.
        // Node: MemberExpr arr.
        GateDefect{"Fixture210_4a_ArrayElementAddressInGlobalInit",
                   R"(
        struct sub_i { int x; };
        struct has_sub_arr { struct target t; struct sub_i s; int arr[4]; };
        static int *g_elem = &((struct has_sub_arr *)0)->arr[2];
      )",
                   "fs/fuse/test.c", "g_elem", "arr"},
        // 210-4a: nested field address in a global array initializer.
        // Node: MemberExpr s.x.
        GateDefect{"Fixture210_4a_NestedFieldAddressInGlobalArrayInit",
                   R"(
        struct sub_i { int x; };
        struct has_sub_arr { struct target t; struct sub_i s; int arr[4]; };
        static int *g_in_arr[2] = { 0, &((struct has_sub_arr *)0)->s.x };
      )",
                   "fs/fuse/test.c", "g_in_arr", "s.x"},
        // 210-4a: array element address in a nested global initializer.
        // Node: MemberExpr arr.
        GateDefect{"Fixture210_4a_ArrayElementAddressInNestedGlobalInit",
                   R"(
        struct sub_i { int x; };
        struct has_sub_arr { struct target t; struct sub_i s; int arr[4]; };
        static struct { int *p; } g_in_nest = { .p = &((struct has_sub_arr *)0)->arr[1] };
      )",
                   "fs/fuse/test.c", "g_in_nest", "arr"},
        // 210-4b: global opaque-slot array initializer skips slot checks.
        // Node: InitListExpr `.priv = &g_x`.
        GateDefect{"Fixture210_4b_GlobalOpaqueSlotArrayInitSkipped",
                   R"(
        static int g_x;
        static struct wpc g_wpc_arr[1] = { { .priv = &g_x } };
        int read_wpc(struct wpc *w) {
          struct target *t = w->priv;
          return t ? t->id : 0;
        }
      )",
                   "fs/fuse/test.c", "g_wpc_arr", "priv", /*file_roots=*/false,
                   /*wpc_slot=*/true},
        // 210-4b: global opaque-slot nested initializer skips slot checks.
        // Node: InitListExpr `.priv = &g_x`.
        GateDefect{"Fixture210_4b_GlobalOpaqueSlotNestedInitSkipped",
                   R"(
        static int g_x;
        static struct { struct wpc w; } g_wpc_nest = { .w = { .priv = &g_x } };
        int read_wpc(struct wpc *w) {
          struct target *t = w->priv;
          return t ? t->id : 0;
        }
      )",
                   "fs/fuse/test.c", "g_wpc_nest", "priv", /*file_roots=*/false,
                   /*wpc_slot=*/true},
        // 210-4c: `&x->f` in a void pointer array initializer.
        // Node: InitListExpr `&ff->id`.
        GateDefect{"Fixture210_4c_FieldAddressInVoidPointerArrayInit",
                   R"(
        void byte_copy_arr_init(struct target *ff, void *dst) {
          void *arr[1] = { &ff->id };
          __builtin_memcpy(dst, arr[0], sizeof(*ff));
        }
      )",
                   "fs/fuse/test.c", "byte_copy_arr_init", "id"},
        // A typed local keeps the address of a field.
        GateDefect{"LocalThenArithmetic",
                   R"(
        void local_then_add(struct target *ff) {
          int *p = &ff->id;
          *(p + 2) = 0;
        }
      )",
                   "fs/fuse/test.c", "local_then_add", "pointer arithmetic on member target.id"},
        // An index is an addition too.
        GateDefect{"LocalThenSubscript",
                   R"(
        void local_then_index(struct target *ff) {
          int *p;
          p = &ff->id;
          p[2] = 0;
        }
      )",
                   "fs/fuse/test.c", "local_then_index", "subscript on member target.id"},
        // And so is a step.
        GateDefect{"LocalStepped",
                   R"(
        void local_stepped(struct target *ff) {
          int *p = &ff->id;
          p++;
          *p = 0;
        }
      )",
                   "fs/fuse/test.c", "local_stepped", "pointer arithmetic on member target.id"},
        GateDefect{"LocalAddedTo",
                   R"(
        void local_added_to(struct target *ff) {
          int *p = &ff->id;
          p += 2;
          *p = 0;
        }
      )",
                   "fs/fuse/test.c", "local_added_to", "pointer arithmetic on member target.id"},
        // A copy of the local is the address still.
        GateDefect{"CopyOfLocalCast",
                   R"(
        void copy_cast(struct target *ff) {
          int *p = &ff->id;
          int *q = p;
          *(void **)((char *)q + 8) = 0;
        }
      )",
                   "fs/fuse/test.c", "copy_cast", "casts address of member target.id:66 q"},
        // A function of fs/fuse takes it on.
        GateDefect{"ThroughParameter",
                   R"(
        static void add_two(int *p) { *(p + 2) = 0; }
        void through_parameter(struct target *ff) { add_two(&ff->id); }
      )",
                   "fs/fuse/test.c", "add_two", "pointer arithmetic on member target.id"},
        GateDefect{"ThroughConditional",
                   R"(
        void through_conditional(struct target *ff, int *q, int n) {
          *((n ? &ff->id : q) + 2) = 0;
        }
      )",
                   "fs/fuse/test.c", "through_conditional", "pointer arithmetic on member target.id"},
        // Who calls it does not see what it is of.
        GateDefect{"ReturnedAddress",
                   R"(
        static int *id_of(struct target *ff) { return &ff->id; }
        void use_returned(struct target *ff) { *(id_of(ff) + 2) = 0; }
      )",
                   "fs/fuse/test.c", "id_of", "returns address of member target.id"},
        // Who reads it from another object goes on from there.
        GateDefect{"ThroughField",
                   R"(
        struct holder { int *p; };
        void stored(struct holder *h, struct target *ff) { h->p = &ff->id; }
        void through_field(struct holder *h) { *(h->p + 2) = 0; }
      )",
                   "fs/fuse/test.c", "through_field", "pointer arithmetic on member target.id"},
        GateDefect{"ThroughFieldOfAnInitializer",
                   R"(
        struct holder { int n; int *p; };
        void through_initializer(struct target *ff) {
          struct holder h = { .p = &ff->id };
          h.p[2] = 0;
        }
      )",
                   "fs/fuse/test.c", "through_initializer", "subscript on member target.id"},
        // A copy of more than the part, of none that is known, and of one that
        // grows.
        GateDefect{"SizedSlotTooLarge",
                   R"(
        struct arg { unsigned size; const void *value; };
        void too_large(struct arg *a, struct target *ff) {
          a[0].size = sizeof(ff->id) + 1;
          a[0].value = &ff->id;
        }
      )",
                   "fs/fuse/test.c", "too_large", "target.id"},
        GateDefect{"SizedSlotOfAnother",
                   R"(
        struct arg { unsigned size; const void *value; };
        void of_another(struct arg *a, struct target *ff) {
          a[1].size = sizeof(ff->id);
          a[0].value = &ff->id;
        }
      )",
                   "fs/fuse/test.c", "of_another", "target.id"},
        GateDefect{"SizedSlotThatGrows",
                   R"(
        struct arg { unsigned size; const void *value; };
        void grows(struct arg *a, struct target *ff) {
          a->size = sizeof(ff->id);
          a->size += 4;
          a->value = &ff->id;
        }
      )",
                   "fs/fuse/test.c", "grows", "target.id"},
        GateDefect{"AddressOfLocal",
                   R"(
        void address_of_local(struct target *ff) {
          int *p = &ff->id;
          int **pp = &p;
          *(*pp + 2) = 0;
        }
      )",
                   "fs/fuse/test.c", "address_of_local",
                   "takes address of a pointer to member target.id"},
        GateDefect{"ArrayDecayThenAdd",
                   R"(
        struct many { struct target t; int arr[4]; void *next; };
        void decay_then_add(struct many *m) { *(m->arr + 6) = 0; }
      )",
                   "fs/fuse/test.c", "decay_then_add", "pointer arithmetic on member many.arr"},
        GateDefect{"NestedFieldCast",
                   R"(
        struct sub { int x, y; };
        struct has_sub { struct target t; struct sub s; void *next; };
        void nested_cast(struct has_sub *h) {
          *(void **)((char *)&h->s.y + 4) = 0;
        }
      )",
                   "fs/fuse/test.c", "nested_cast",
                   "casts address of member has_sub.s:66 h->s.y"},
        GateDefect{"ElementCast",
                   R"(
        struct sub { int x, y; };
        struct has_subs { struct target t; struct sub s[2]; void *next; };
        void element_cast(struct has_subs *h) {
          *(void **)((char *)&h->s[1].y + 4) = 0;
        }
      )",
                   "fs/fuse/test.c", "element_cast",
                   "casts address of member has_subs.s:66 h->s[1].y"},
        GateDefect{"SizedSlotUnknown",
                   R"(
        struct arg { unsigned size; const void *value; };
        void unknown_size(struct arg *a, struct target *ff, unsigned n) {
          a->size = n;
          a->value = &ff->id;
        }
      )",
                   "fs/fuse/test.c", "unknown_size",
                   "stores address of member target.id"},
        GateDefect{"SlotOfLocal",
                   R"(
        struct arg { unsigned size; const void *value; };
        struct plain { void *kept; };
        void slot_of_local(struct plain *a, struct target *ff) {
          int *p = &ff->id;
          a->kept = p;
        }
      )",
                   "fs/fuse/test.c", "slot_of_local",
                   "stores address of member target.id:67 p"},
        // A comma and a statement expression give their last value on.
        GateDefect{"ThroughStatements",
                   R"(
        void through_statements(struct target *ff, int n) {
          int m = 0, *p = (n++, ({ int *q = &ff->id; q; }));
          *(p + 2) = m;
        }
      )",
                   "fs/fuse/test.c", "through_statements",
                   "pointer arithmetic on member target.id:65 p"},
        // va_arg has it, and no parameter.
        GateDefect{"ThroughVariadic",
                   R"(
        static int take_any(int n, ...) { return n; }
        void through_variadic(struct target *ff) { take_any(1, &ff->id); }
      )",
                   "fs/fuse/test.c", "through_variadic",
                   "gives no parameter the address of member target.id"},
        GateDefect{"ThroughIndirectCall",
                   R"(
        void through_pointer(void (*fn)(int *), struct target *ff) {
          fn(&ff->id);
        }
      )",
                   "fs/fuse/test.c", "through_pointer",
                   "indirect call the address of member target.id",
                   /*file_roots=*/true},
        GateDefect{"ThroughStatic",
                   R"(
        void through_static(struct target *ff) {
          static int *kept;
          kept = &ff->id;
        }
      )",
                   "fs/fuse/test.c", "through_static",
                   "stores address of member target.id"},
        GateDefect{"IntoAnElement",
                   R"(
        void into_element(struct target *ff) {
          int *kept[2] = { [1] = &ff->id };
          kept[1][2] = 0;
        }
      )",
                   "fs/fuse/test.c", "into_element",
                   "stores address of member target.id"},
        // Others may read it.
        GateDefect{"StoredOutsideFuse",
                   R"(
# 1 "/src/include/linux/holder.h"
        struct holder { int *p; };
# 1 "/src/fs/fuse/test.c"
        void outside(struct holder *h, struct target *ff) { h->p = &ff->id; }
      )",
                   "fs/fuse/test.c", "outside",
                   "stores address of member target.id"},
        GateDefect{"IndexBeyondArray",
                   R"(
        struct many { struct target t; int arr[4]; void *next; };
        void index_beyond(struct many *m) { m->arr[4] = 0; }
      )",
                   "fs/fuse/test.c", "index_beyond",
                   "subscript on member many.arr"},
        GateDefect{"CastToOtherLayout",
                   R"(
        struct in { unsigned size; const void *value; };
        struct wide { unsigned long size; void *value; void *more; };
        struct has_in { struct target t; struct in in[2]; };
        void to_wide(struct has_in *h) {
          struct wide *w = (struct wide *)h->in;
          w->more = 0;
        }
      )",
                   "fs/fuse/test.c", "to_wide",
                   "casts address of member has_in.in"},
        // Each function that the field may have takes it on.
        GateDefect{"ThroughCallback",
                   R"(
        struct cb { void (*end)(int *); };
        static void end_adds(int *p) { *(p + 2) = 0; }
        void through_callback(struct cb *c, struct target *ff) {
          c->end(&ff->id);
        }
      )",
                   "fs/fuse/test.c", "end_adds",
                   "pointer arithmetic on member target.id",
                   /*file_roots=*/true},
        // What may be no element does not step.
        GateDefect{"ArrayOrNot",
                   R"(
        struct many { struct target t; int arr[4]; int one; void *next; };
        void array_or_not(struct many *m, int n) {
          int *p = m->arr;
          if (n) p = &m->one;
          p++;
        }
      )",
                   "fs/fuse/test.c", "array_or_not",
                   "pointer arithmetic on member many.arr"},
        GateDefect{"GlobalComparesAddress",
                   R"(
        static int g_compares = &((struct box *)0)->val == 0;
      )",
                   "fs/fuse/test.c", "g_compares",
                   "takes address of member box.val"},
        // Others may store functions of their own there.
        GateDefect{"ThroughCallbackOfOthers",
                   R"(
# 1 "/src/include/linux/cb.h"
        struct cb { void (*end)(int *); };
# 1 "/src/fs/fuse/test.c"
        static void end_reads(int *p) { (void)*p; }
        void through_others(struct cb *c, struct target *ff) {
          c->end(&ff->id);
        }
      )",
                   "fs/fuse/test.c", "through_others",
                   "gives an indirect call the address of member target.id",
                   /*file_roots=*/true},
        GateDefect{"CastToUnion",
                   R"(
        union either { long one; void *other; };
        struct has_long { struct target t; struct { long one; } in; };
        void to_union(struct has_long *h) {
          union either *e = (union either *)&h->in;
          e->other = 0;
        }
      )",
                   "fs/fuse/test.c", "to_union",
                   "casts address of member has_long.in"},
        GateDefect{"CastFromUnion",
                   R"(
        union either { long one; void *other; };
        struct one { long one; };
        struct has_union { struct target t; union either in; };
        void from_union(struct has_union *h) {
          struct one *e = (struct one *)&h->in;
          e->one = 0;
        }
      )",
                   "fs/fuse/test.c", "from_union",
                   "casts address of member has_union.in"},
        GateDefect{"AddressOfElementPointer",
                   R"(
        struct many { struct target t; int arr[4]; void *next; };
        void address_of_element(struct many *m) {
          int *p = m->arr;
          int **pp = &p;
          *pp += 6;
        }
      )",
                   "fs/fuse/test.c", "address_of_element",
                   "takes address of a pointer to member many.arr"},
        GateDefect{"IndexBeforeArray",
                   R"(
        struct many { struct target t; int arr[4]; void *next; };
        void index_before(struct many *m) { m->arr[-1] = 0; }
      )",
                   "fs/fuse/test.c", "index_before",
                   "subscript on member many.arr"},
        // Another member of a union reads the address as a number.
        GateDefect{"StoredInUnion",
                   R"(
        struct number { union { int *p; long n; }; };
        void stored_in_union(struct number *u, struct target *ff) {
          u->p = &ff->id;
          *(int *)(u->n + 8) = 0;
        }
      )",
                   "fs/fuse/test.c", "stored_in_union",
                   "stores address of member target.id"},
        // An arm of a conditional is no comparison.
        GateDefect{"SlotThroughConditional",
                   R"(
        int store_first(struct file *f, struct target *t) {
          f->private_data = t;
          return 0;
        }
        void through_arm(struct file *f, void *dst, int n) {
          void *p = n ? f->private_data : 0;
          __builtin_memcpy(dst, p, 8);
        }
      )",
                   "fs/fuse/test.c", "through_arm",
                   "raw void * use of opaque slot file.private_data"},
        // What was stored as one type is read as another.
        GateDefect{"SlotReadAsAnother",
                   R"(
        struct pun { long words[8]; };
        int store_it(struct file *f, struct target *t) {
          f->private_data = t;
          return 0;
        }
        void read_pun(struct file *f) {
          struct pun *p = f->private_data;
          p->words[1] = 0;
        }
      )",
                   "fs/fuse/test.c", "read_pun",
                   "reads opaque slot file.private_data as pun"}),
    [](const ::testing::TestParamInfo<GateDefect> &param) {
      return std::string(param.param.name);
    });

// A value that is derived from a tracked object, by one more step than the rule
// for the object itself asks about.
// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    DerivedValue, GateDefectTest,
    ::testing::Values(
        GateDefect{.name = "ReturnedAddress",
                   .code = R"(
        int *gives_back(struct target *ff) { return &ff->id; }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "gives_back",
                   .node = "returns address of member target.id"},
        GateDefect{.name = "CastThatKeepsTheType",
                   .code = R"(
        void same_type(struct target *ff) { *((int *)&ff->id + 1) = 0; }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "same_type",
                   .node = "pointer arithmetic on member target.id"},
        GateDefect{.name = "VolatileCastThenIndex",
                   .code = R"(
        void volatile_index(struct target *ff) {
          ((volatile int *)&ff->id)[1] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "volatile_index",
                   .node = "subscript on member target.id"},
        GateDefect{.name = "ReadOnceInAnArm",
                   .code = R"(
        int store_first(struct file *f, struct target *t) {
          f->private_data = t;
          return 0;
        }
        void once_in_arm(struct file *f, void *dst, int n) {
          void *p = n ? ({ (void)0; *(void *volatile *)&f->private_data; }) : 0;
          __builtin_memcpy(dst, p, 8);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "once_in_arm",
                   .node = "of opaque slot file.private_data"},
        GateDefect{.name = "SlotPointerCopied",
                   .code = R"(
        int store_first(struct file *f, struct target *t) {
          f->private_data = t;
          return 0;
        }
        void copied_pp(struct fsc_ctx *c, struct file *f, void *dst) {
          c->fudptr = &f->private_data;
          void **pp = c->fudptr;
          __builtin_memcpy(dst, *pp, 8);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "copied_pp",
                   .node = "opaque slot pointer fsc_ctx.fudptr"},
        GateDefect{.name = "SlotPointerIndexed",
                   .code = R"(
        int store_first(struct file *f, struct target *t) {
          f->private_data = t;
          return 0;
        }
        void indexed_pp(struct fsc_ctx *c, struct file *f, void *dst) {
          c->fudptr = &f->private_data;
          __builtin_memcpy(dst, c->fudptr[0], 8);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "indexed_pp",
                   .node = "opaque slot pointer fsc_ctx.fudptr"},
        GateDefect{.name = "UnionReadsANumber",
                   .code = R"(
        void as_number(struct target *ff, void *dst) {
          union { struct target *ff; unsigned long w; } u = { .ff = ff };
          __builtin_memcpy(dst, (void *)u.w, 8);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "as_number",
                   .node = "union"},
        GateDefect{.name = "UnionOfAFile",
                   .code = R"(
        void file_union(struct file *f, void *dst) {
          union { struct file *f; void *p; } u;
          u.f = f;
          __builtin_memcpy(dst, u.p, 8);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "file_union",
                   .node = "union",
                   .file_roots = true},
        GateDefect{.name = "UnionOfTwoTrackedTypes",
                   .code = R"(
        void two_kinds(struct target *t) {
          struct { union { struct target *a; struct mid *b; }; } u = {};
          u.a = t;
          u.b->x = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "two_kinds",
                   .node = "union member access on tracked type:65 u.a"},
        GateDefect{.name = "UnionReadsTheBytesOfAnObject",
                   .code = R"(
        void its_bytes(unsigned long *out) {
          struct { union { struct target val; unsigned long w[9]; }; } u = {};
          *out = u.w[0];
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "its_bytes",
                   .node = "union member access on tracked type:65 u.w"},
        GateDefect{.name = "NamedUnionOfOneThatTells",
                   .code = R"(
        struct told { int type; union { struct target *a; long n; } u; };
        long not_told(struct told *t) { return t->u.n; }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "not_told",
                   .node = "union member access on tracked type:64 t->u.n"},
        GateDefect{.name = "SlotFilledWithAnother",
                   .code = R"(
        struct wpc_like { void *priv; };
        void ext_fill(int n, void *priv);
        struct plain { int n; };
        int fill_other(struct wpc_like *w, struct plain *p) {
          struct target *ff = w->priv;
          ext_fill(1, p);
          return ff->id;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "fill_other",
                   .node = "incompatible store into opaque slot wpc_like.priv",
                   .callers = true},
        GateDefect{.name = "ErrorIsNoFormatsArgument",
                   .code = R"(
        long PTR_ERR(const void *p);
        __attribute__((format(printf, 2, 3)))
        int ext_log(long n, const char *fmt, ...);
        void no_format(struct target *ff) { ext_log(PTR_ERR(ff), "x"); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "no_format",
                   .node = "PTR_ERR"},
        GateDefect{.name = "ErrorToOneThatKeepsIt",
                   .code = R"(
        long PTR_ERR(const void *p);
        void ext_number(long n);
        void keeps_number(struct target *ff) { ext_number(PTR_ERR(ff)); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "keeps_number",
                   .node = "PTR_ERR"},
        GateDefect{.name = "TakesAnArgumentWithoutAParameter",
                   .code = R"(
        void takes(int n, ...) {
          __builtin_va_list a;
          __builtin_va_start(a, n);
          *__builtin_va_arg(a, int *) = 0;
          __builtin_va_end(a);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "takes",
                   .node = "no parameter"},
        GateDefect{.name = "ErrCastOfAnObject",
                   .code = R"(
        void *ERR_CAST(const void *p);
        void err_cast(struct target *ff, void *dst) {
          void *p = ERR_CAST(ff);
          __builtin_memcpy(dst, p, sizeof(*ff));
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "err_cast",
                   .node = "ERR_CAST"},
        GateDefect{.name = "PtrErrToAPointer",
                   .code = R"(
        long PTR_ERR(const void *p);
        void ptr_err(struct target *ff, void *dst) {
          *(long *)dst = PTR_ERR(ff);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "ptr_err",
                   .node = "PTR_ERR"},
        GateDefect{.name = "ErrPtrOfAPointer",
                   .code = R"(
        struct target *from_number(void *vp) { return ERR_PTR((long)vp); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "from_number",
                   .node = "ERR_PTR"},
        GateDefect{.name = "OwnerCopiedToVoid",
                   .code = R"(
        static void own(fl_owner_t id, void *d) {
          void *p = id;
          __builtin_memcpy(d, p, sizeof(struct file));
        }
        void give_owner(struct file *f, void *d) { own((fl_owner_t)f, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "own",
                   .node = "fl_owner_t",
                   .file_roots = true},
        GateDefect{.name = "OwnerThroughANumber",
                   .code = R"(
        static void own(fl_owner_t id, void *d) {
          unsigned long n = (unsigned long)id;
          __builtin_memcpy(d, (void *)n, sizeof(struct file));
        }
        void give_owner(struct file *f, void *d) { own((fl_owner_t)f, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "own",
                   .node = "makes a pointer of a number",
                   .file_roots = true},
        GateDefect{.name = "UnionInAGlobal",
                   .code = R"(
        union mixed { struct target *a; long n; };
        static unsigned long g_u = sizeof(((union mixed *)0)->n);
      )",
                   .file = "fs/fuse/test.c",
                   .func = "g_u",
                   .node = "union member access on tracked type:64"},
        GateDefect{.name = "ErrorToAnIndirectCall",
                   .code = R"(
        long PTR_ERR(const void *p);
        void by_number(void (*fn)(long), struct target *ff) {
          fn(PTR_ERR(ff));
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "by_number",
                   .node = "PTR_ERR"},
        GateDefect{.name = "ErrorToAFormatOfAList",
                   .code = R"(
        long PTR_ERR(const void *p);
        __attribute__((format(printf, 1, 0)))
        int ext_vlog(const char *fmt, long n);
        void no_arguments(struct target *ff) { ext_vlog("x", PTR_ERR(ff)); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "no_arguments",
                   .node = "PTR_ERR"},
        GateDefect{.name = "ErrorAsALongerNumber",
                   .code = R"(
        long PTR_ERR(const void *p);
        unsigned long longer(struct target *ff) {
          return (unsigned long)PTR_ERR(ff);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "longer",
                   .node = "PTR_ERR"},
        GateDefect{.name = "ErrorAsAPointer",
                   .code = R"(
        long PTR_ERR(const void *p);
        void as_pointer(struct target *ff) {
          ext_take_void((void *)PTR_ERR(ff));
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "as_pointer",
                   .node = "PTR_ERR"},
        GateDefect{.name = "ErrorStepped",
                   .code = R"(
        long PTR_ERR(const void *p);
        long stepped_number(struct target *ff) { return PTR_ERR(ff) + 1; }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "stepped_number",
                   .node = "PTR_ERR"},
        GateDefect{.name = "CleanupTakesAPart",
                   .code = R"(
        void ext_clean(int **p);
        void part_cleaned(struct target *ff) {
          int *x __attribute__((cleanup(ext_clean))) = &ff->id;
          (void)x;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "part_cleaned",
                   .node = "gives a cleanup the address of member"},
        GateDefect{.name = "CleanupOfAnArray",
                   .code = R"(
        void ext_clean(struct target *(*p)[1]);
        void array_cleaned(struct target *ff) {
          struct target *x[1] __attribute__((cleanup(ext_clean)));
          x[0] = ff;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "array_cleaned",
                   .node = "cleanup"},
        GateDefect{.name = "CleanupOfOthers",
                   .code = R"(
        void ext_clean(struct file **p);
        void file_cleaned(struct file *f) {
          struct file *x __attribute__((cleanup(ext_clean))) = f;
          (void)x;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "file_cleaned",
                   .node = "cleanup",
                   .file_roots = true},
        GateDefect{.name = "ObjectWithoutAPrototype",
                   .code = R"(
        void by_old(void (*fn)(), struct target *ff) { fn(ff); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "by_old",
                   .node = "no parameter"},
        GateDefect{.name = "CallbackToAnIndirectCall",
                   .code = R"(
        static void done(void *data) {
          struct target *ff = data;
          ff->id = 0;
        }
        void calls_it(struct target *ff) { ext_caller(done, ff); }
        void sets_it(void (*set)(void (*)(void *))) { set(done); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "sets_it",
                   .node = "gives done, which",
                   .callers = true},
        GateDefect{.name = "CallbackToOneOfOurs",
                   .code = R"(
        static void done(void *data) {
          struct target *ff = data;
          ff->id = 0;
        }
        void calls_it(struct target *ff) { ext_caller(done, ff); }
        static void own_set(void (*fn)(void *)) { (void)fn; }
        void sets_it(void) { own_set(done); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "sets_it",
                   .node = "gives done, which",
                   .callers = true},
        GateDefect{.name = "CallbackToOneNotKnownToCallBack",
                   .code = R"(
        static void done(void *data) {
          struct target *ff = data;
          ff->id = 0;
        }
        void calls_it(struct target *ff) { ext_caller(done, ff); }
        void ext_set(void (*fn)(void *));
        void sets_it(void) { ext_set(done); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "sets_it",
                   .node = "gives done, which",
                   .callers = true},
        GateDefect{.name = "OwnerToAnotherPointer",
                   .code = R"(
        static void own(fl_owner_t id, void *d) {
          void *p = id;
          (void)p;
        }
        void give_owner(struct file *f, void *d) { own((fl_owner_t)f, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "own",
                   .node = "fl_owner_t goes to another type:64",
                   .file_roots = true},
        GateDefect{.name = "OwnerStepped",
                   .code = R"(
        static void own(fl_owner_t id, void *d) {
          ext_take_void(id + 1);
        }
        void give_owner(struct file *f, void *d) { own((fl_owner_t)f, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "own",
                   .node = "fl_owner_t goes to another type:64",
                   .file_roots = true},
        GateDefect{.name = "OwnerToAFunction",
                   .code = R"(
        static void own(fl_owner_t id, void *d) {
          ext_take_void(id);
        }
        void give_owner(struct file *f, void *d) { own((fl_owner_t)f, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "own",
                   .node = "fl_owner_t goes to another type:64",
                   .file_roots = true},
        GateDefect{.name = "OwnerToAnIndirectCall",
                   .code = R"(
        static void own(fl_owner_t id, void *d) {
          void (*fn)(fl_owner_t) = ext_owner;
          fn(id);
        }
        void give_owner(struct file *f, void *d) { own((fl_owner_t)f, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "own",
                   .node = "fl_owner_t goes to another type:65",
                   .file_roots = true},
        GateDefect{.name = "OwnerPrinted",
                   .code = R"(
        static void own(fl_owner_t id, void *d) {
          _printk("%p", id);
        }
        void give_owner(struct file *f, void *d) { own((fl_owner_t)f, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "own",
                   .node = "fl_owner_t goes to another type:64",
                   .file_roots = true},
        GateDefect{.name = "ContainerOfAPart",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        void sends(struct req *r, struct io *ia) { r->args = &ia->ap.args; }
        void past_pages(struct req *r) {
          struct part_pages *ap = ({
            void *__mptr = (void *)(r->args);
            (struct part_pages *)(__mptr -
                                  __builtin_offsetof(struct part_pages, args));
          });
          ((void **)(ap + 1))[1] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "past_pages",
                   .node = "pointer arithmetic on member io.ap"},
        GateDefect{.name = "DirectContainerOfAPart",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        void past_direct(struct io *ia) {
          struct part_pages *ap =
              (struct part_pages *)((void *)(&ia->ap.args) -
                                    __builtin_offsetof(struct part_pages, args));
          ((void **)ap)[4] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "past_direct",
                   .node = "casts address of member io.ap"},
        GateDefect{.name = "PartThroughAnAddress",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        void through_address(struct io *ia) {
          struct part_args *a = &(&ia->ap)->args;
          ((void **)a)[4] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_address",
                   .node = "casts address of member io.ap"},
        GateDefect{.name = "PartThroughAChoice",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        void through_choice(struct io *ia, struct part_pages *own, int n) {
          struct part_args *a = &(n ? own : &ia->ap)->args;
          ((void **)a)[4] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_choice",
                   .node = "casts address of member io.ap"},
        GateDefect{.name = "PartThroughAStatement",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        void through_statement(struct io *ia) {
          struct part_args *a = &({ struct part_pages *p = &ia->ap; p; })->args;
          ((void **)a)[4] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_statement",
                   .node = "casts address of member io.ap"},
        GateDefect{.name = "PartThroughAStep",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        void through_step(struct io *ia, struct part_pages *p, int n) {
          struct part_args *a = &(n, p = &ia->ap)->args;
          ((void **)a)[4] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_step",
                   .node = "casts address of member io.ap"},
        GateDefect{.name = "PartThroughAnIncrement",
                   .code = R"(
        struct item { int a, b; };
        struct items { struct target *ff; struct item many[4]; };
        void through_increment(struct items *in) {
          struct item *p = in->many;
          int *b = &(p++)->b;
          b[9] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_increment",
                   .node = "subscript on member items.many"},
        GateDefect{.name = "PartThroughAContainerOf",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        void through_container(struct io *ia) {
          struct part_args *a = &ia->ap.args;
          int *n = &({
            void *__mptr = (void *)(a);
            (struct part_pages *)(__mptr -
                                  __builtin_offsetof(struct part_pages, args));
          })->n;
          n[9] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_container",
                   .node = "subscript on member io.ap"},
        GateDefect{.name = "PartThroughTwoAddresses",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        void through_two(struct io *ia) {
          struct part_pages *p = &ia->ap;
          void **base = &(&p->args)->base;
          base[9] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_two",
                   .node = "subscript on member io.ap"},
        GateDefect{.name = "PartThroughAnElvis",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        void through_elvis(struct io *ia, struct part_pages *own) {
          struct part_args *a = &(own ?: &ia->ap)->args;
          ((void **)a)[4] = 0;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "through_elvis",
                   .node = "address of member io.ap"},
        GateDefect{.name = "SlotFilledWithNullAlone",
                   .code = R"(
        struct wpc_like { void *priv; };
        int null_filled(struct wpc_like *w) {
          struct target *ff = w->priv;
          w->priv = 0;
          return ff->id;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "null_filled",
                   .node = "reads opaque slot wpc_like.priv, which none fills"},
        GateDefect{.name = "StoredAddressOfASlotInAPart",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        void stores_slot(struct io *ia, void ***out) {
          *out = &ia->ap.args.base;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "stores_slot",
                   .node = "stores address of member io.ap"},
        GateDefect{.name = "OwnFunctionAsAnotherType",
                   .code = R"(
        struct part_args { void (*end)(struct part_args *); void *base; };
        struct part_pages { struct part_args args; int n; };
        struct io { struct target *ff; struct part_pages ap; };
        struct req { struct part_args *args; };
        static void bad_end(struct target *t, struct part_args *p) {
          t->id = p->base != 0;
        }
        void sets_end(struct io *ia) { ia->ap.args.end = (void *)bad_end; }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "sets_end",
                   .node = "casts bad_end to another type"},
        GateDefect{.name = "OwnFunctionAsAnotherTypeInATable",
                   .code = R"(
        struct ends { void (*end)(void); };
        static void bad_end(int n) { (void)n; }
        static const struct ends k_ends = { .end = (void *)bad_end };
      )",
                   .file = "fs/fuse/test.c",
                   .func = "k_ends",
                   .node = "casts bad_end to another type"},
        GateDefect{.name = "ErrorToAFormatThatReads",
                   .code = R"(
        long PTR_ERR(const void *p);
        __attribute__((format(scanf, 1, 2)))
        int ext_scan(const char *fmt, ...);
        void scans(struct target *ff) { ext_scan("%ld", PTR_ERR(ff)); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "scans",
                   .node = "PTR_ERR"},
        GateDefect{.name = "CleanupTakesTheObject",
                   .code = R"(
        static void stash_it(void *p) { ext_take_void(*(void **)p); }
        void cleaned(struct target *ff) {
          struct target *x __attribute__((cleanup(stash_it))) = ff;
          (void)x;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "cleaned",
                   .node = "cleanup"},
        GateDefect{.name = "AddressInAssembly",
                   .code = R"(
        void in_asm(struct target *ff) {
          __asm__("movl $0, 4(%0);" :: "r"(&ff->id) : "memory");
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "in_asm",
                   .node = "member target.id"},
        GateDefect{.name = "ObjectToAVariadic",
                   .code = R"(
        static void va(int n, ...) {
          __builtin_va_list a;
          __builtin_va_start(a, n);
          __builtin_va_end(a);
        }
        void to_variadic(struct target *ff) { va(1, ff); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "to_variadic",
                   .node = "no parameter"},
        GateDefect{.name = "AddressThroughALocalFunctionPointer",
                   .code = R"(
        void by_pointer(void (*fn)(void *), struct target *ff) { fn(&ff->id); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "by_pointer",
                   .node = "member target.id",
                   .file_roots = true},
        GateDefect{.name = "OwnFunctionWithATrustedName",
                   .code = R"(
        static void list_stash(void *p, void *d) { __builtin_memcpy(d, p, 64); }
        void trusts_name(struct target *ff, void *d) { list_stash(ff, d); }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "trusts_name",
                   .node = "void *",
                   .callers = true},
        GateDefect{.name = "CallbackCalledDirectly",
                   .code = R"(
        static void done(void *data) {
          struct target *ff = data;
          ff->id = 0;
        }
        void both_ways(struct target *ff, void *vp) {
          ext_caller((void (*)(void *))0, ff);
          ext_caller(done, ff);
          done(vp);
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "both_ways",
                   .node = "cb_param",
                   .callers = true},
        GateDefect{.name = "CallbackKeptByOthers",
                   .code = R"(
        struct keeps { void (*fn)(void *); };
        static void done(void *data) {
          struct target *ff = data;
          ff->id = 0;
        }
        void keeps_it(struct keeps *k, struct target *ff) {
          ext_caller(done, ff);
          k->fn = done;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "keeps_it",
                   .node = "gives done, which",
                   .callers = true},
        GateDefect{.name = "CallbackInATable",
                   .code = R"(
        struct keeps { void (*fn)(void *); };
        static void done(void *data) {
          struct target *ff = data;
          ff->id = 0;
        }
        void calls_it(struct target *ff) { ext_caller(done, ff); }
        static const struct keeps g_keeps = { .fn = done };
      )",
                   .file = "fs/fuse/test.c",
                   .func = "g_keeps",
                   .node = "gives done, which",
                   .callers = true},
        GateDefect{.name = "SlotThatNothingFills",
                   .code = R"(
        struct wpc_like { void *priv; };
        int not_filled(struct wpc_like *w) {
          struct target *ff = w->priv;
          return ff->id;
        }
      )",
                   .file = "fs/fuse/test.c",
                   .func = "not_filled",
                   .node = "wpc_like.priv"}),
    [](const ::testing::TestParamInfo<GateDefect> &param) {
      return std::string(param.param.name);
    });

struct GateNear {
  std::string_view name;
  std::string_view code;
  bool file_roots = false;
  bool wpc_slot = false;
};

class GateNearTest : public ::testing::TestWithParam<GateNear> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(GateNearTest, KernelFormStaysAccepted) {
  const GateNear &n = GetParam();
  EXPECT_THAT(RunGateOn(n.code, GateCfg(n.file_roots, n.wpc_slot)).refusals,
              IsEmpty())
      << n.code;
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, GateNearTest,
    ::testing::Values(
        GateNear{"Near210_1a_KernelAllocHooksStaysAccepted",
                 R"(
        static struct target *near_1a_kernel_alloc_hooks(void) {
          return ({
            const size_t __obj_size = size_mul(sizeof(struct target), 1);
            (struct target *)({
              static struct alloc_tag_counters _alloc_tag_cntr = {};
              static struct alloc_tag _alloc_tag = { .x = 1 };
              (void)_alloc_tag_cntr;
              ({
                void *_res;
                if (mem_alloc_profiling_enabled()) {
                  struct alloc_tag *_old;
                  _old = alloc_tag_save(&_alloc_tag);
                  _res = _kzalloc_noprof(__obj_size, 0, ((kmalloc_token_t){}));
                  alloc_tag_restore(&_alloc_tag, _old);
                } else {
                  _res = _kzalloc_noprof(__obj_size, 0, ((kmalloc_token_t){}));
                }
                _res;
              });
            });
          });
        }
      )"},
        // fuse_parse_param, fuse_iomap_read_folio_range whose slot
        // iomap_file_buffered_write fills, and fuse_passthrough_open.
        GateNear{"NearFormsOfTheKernel",
                 R"(
        struct told { int type; union { char *s; struct file *f; }; };
        struct wpc_like { void *priv; };
        void ext_fill(int n, struct file *priv);
        long PTR_ERR(const void *p);
        __attribute__((format(printf, 1, 2)))
        int ext_log(const char *fmt, ...);
        char *near_told(struct told *t) { return t->type ? t->s : 0; }
        int near_filled(struct wpc_like *w) {
          struct file *f = w->priv;
          return f != 0;
        }
        void near_fill(struct file *f) {
          ext_fill(1, f);
          ext_log("%d %ld", 1, PTR_ERR(f));
        }
      )",
                 /*file_roots=*/true},
        // The tables of a tracepoint of fuse_trace.h.
        GateNear{"NearTracepoint",
                 R"(
        #define TRACE_EVENT(name)                                         \
          static void __traceiter_##name(void *data, int n) { (void)n; }  \
          static void *const __tp_func_##name = (void *)__traceiter_##name;
        TRACE_EVENT(sent)
      )"},
        // fl_owner_t's of fs/fuse's own, and a file closed by __free(fput).
        GateNear{"NearOwnersAndErrors",
                 R"(
        long PTR_ERR(const void *p);
        void __free_fput(struct file **p);
        struct lock_like { fl_owner_t owner; };
        static fl_owner_t near_owner(fl_owner_t id, struct lock_like *l) {
          _Static_assert(sizeof(long) == 8, "wide enough");
          fl_owner_t other = id;
          l->owner = id;
          other = 0;
          if (id && id != l->owner) (void)id;
          id;
          ext_owner(other);
          return id;
        }
        static unsigned near_mix(fl_owner_t id) {
          _Bool any = id;
          return any ? (unsigned long)id >> 3 : 0;
        }
        _Bool near_named(void) {
          (void)near_mix;
          return near_mix;
        }
        int near_errors(struct file *f, struct lock_like *l) {
          struct file *x __attribute__((cleanup(__free_fput))) = f;
          int err = PTR_ERR(x);
          l->owner = near_owner((fl_owner_t)f, l);
          return PTR_ERR(f) == -11 ? err : (int)near_mix(l->owner);
        }
        struct pair { struct plain_n { int n; } a, b; };
        int near_own_address(void) {
          struct pair own = {};
          int *n = &(&own)->b.n;
          return n[0];
        }
        int near_slot_pointer(struct fsc_ctx *c, struct file *f) {
          c->fudptr = &f->private_data;
          return !c->fudptr;
        }
      )",
                 /*file_roots=*/true},
        // fuse_read_args_fill's arguments, and fuse_req::args.
        GateNear{"NearPartsThatStayParts",
                 R"(
        struct sub { int x, y; };
        struct arg { unsigned size; const void *value; };
        struct arg_out { unsigned size; void *value; };
        struct has_sub {
          struct target t;
          struct sub s;
          int arr[4];
          struct arg in[3];
        };
        struct holder { struct sub *held; void (*end)(struct sub *); };
        static void end_sub(struct sub *s) { s->x = 0; }
        static int read_part(struct sub *s) { return s ? s->x : 0; }
        int near_parts(struct has_sub *h, struct arg *a, struct holder *to,
                       int n, int i) {
          a[0].size = sizeof(h->s);
          a[0].value = &h->s;
          to->held = &h->s;
          to->held->y = 1;
          int *p = n ? &h->arr[1] : 0;
          if (p && p != h->arr) p[0] = h->arr[i];
          p = &*h->arr;
          for (int *at = h->arr; at < h->arr + 4; at++) at[i] = *(at + n);
          struct arg_out *out = (struct arg_out *)h->in;
          out[i].size = 0;
          to->end(&h->s);
          if (to->held == &h->s) return h->arr[3];
          &h->s;
          ({ &h->s; 0; });
          if (!p || (&h->s, n)) ext_take_int(h->arr[1] ? &n : &i);
          return read_part(to->held) + *h->arr + (int)sizeof(h->arr);
        }
        struct dev_of_others { int fd; };
        int near_dev_of_others(struct file *f, struct target *t, int is_dev) {
          if (is_dev) {
            struct dev_of_others *d = f->private_data;
            return d->fd;
          }
          f->private_data = t;
          return 0;
        }
      )",
                 /*file_roots=*/true},
        GateNear{"NearIdiomsAsTheKernelsWriteThem",
                 R"(
        struct target *near_read_once(struct file *f, struct wpc *w) {
          struct dev_ctx *d = ({
            do {
              if (!(sizeof(f->private_data) == sizeof(long)))
                __compiletime_assert_err();
            } while (0);
            (*(const volatile __typeof__(_Generic((f->private_data),
                                                  char: (char)0,
                                                  default: (f->private_data))) *)
                 &(f->private_data));
          });
          (void)d;
          struct dev_ctx *e = ({ (*(void *const volatile *)&w->priv); });
          (void)e;
          return 0;
        }
        void near_rb_clear(struct target *t, struct rb_node **pp) {
          (void)({
            ((&t->rb)->__rb_parent_color = (unsigned long)(&t->rb));
            0;
          });
          (*pp)->__rb_parent_color = (unsigned long)(*pp);
        }
        struct box *near_box_of_member(struct target *t) {
          return (struct box *)((void *)(&t->link) -
                                __builtin_offsetof(struct box, val.link));
        }
        struct held { struct file *file; };
        void near_read_once_of_held(struct held *h) {
          struct dev_ctx *d = ({
            (*(void *const volatile *)&h->file->private_data);
          });
          (void)d;
        }
        struct target *near_without_mptr(struct list_head *pos) {
          return ({
            (struct target *)((void *)(pos->next) -
                              __builtin_offsetof(struct target, link));
          });
        }
        unsigned long near_number(struct list_head *pos) {
          return (unsigned long)((void *)pos - 8);
        }
        struct box *near_box_of_itself(struct box *b) {
          return (struct box *)((void *)(&b->val.link) -
                                __builtin_offsetof(struct box, val.link));
        }
      )"},
        GateNear{"Near210_1b_KernelAllocTagRecordStaysAccepted",
                 R"(
        static struct target *near_1b_kernel_alloc_tag(void) {
          return ({
            (struct target *)({
              static struct alloc_tag_counters _alloc_tag_cntr = {};
              static struct alloc_tag s = { .x = 1 };
              (void)_alloc_tag_cntr;
              (void)s;
              ({
                void *_res;
                if (mem_alloc_profiling_enabled()) {
                  _res = kzalloc_noprof(sizeof(struct target), 0);
                } else {
                  _res = kzalloc_noprof(sizeof(struct target), 0);
                }
                _res;
              });
            });
          });
        }
      )"},
        GateNear{"Near210_3_KernelKzallocStaysAccepted",
                 R"(
        struct target *near_3_kzalloc(void) {
          return kzalloc(sizeof(struct target), 0);
        }
      )",
                 /*file_roots=*/true},
        GateNear{"Near210_4a_UntrackedNestedFieldStaysAccepted",
                 R"(
        struct sub_i { int x; };
        static int *near_g_nested = &((struct sub_i *)0)->x;
      )"},
        GateNear{"Near210_4b_NullGlobalOpaqueSlotStaysAccepted",
                 R"(
        static struct wpc near_g_wpc = { .priv = 0 };
        void near_fill_wpc(struct wpc *w, struct target *t) { w->priv = t; }
        int near_read_wpc(struct wpc *w) {
          struct target *t = w->priv;
          return t ? t->id : 0;
        }
      )",
                 /*file_roots=*/false, /*wpc_slot=*/true},
        GateNear{"Near210_4c_TypedFieldAddressStaysAccepted",
                 R"(
        void near_4c_typed_field_addr(struct target *t) {
          const int *ip = &t->id;
          (void)ip;
        }
      )"}),
    [](const ::testing::TestParamInfo<GateNear> &param) {
      return std::string(param.param.name);
    });

// A header with functions that a table of the test's own has, and with others.
constexpr std::string_view kDeclared = R"(
# 1 "/src/include/linux/x.h"
struct target { int id; };
struct file { int flags; void *private_data; };
enum { ___GFP_ZERO_BIT = 8 };
void kfree(const void *p);
void *kzalloc(unsigned long size, int flags);
void *kmalloc_from_file(struct file *f, int flags);
void *kmalloc_from_void(void *p, int flags);
int look(struct file *f);
int hide(struct file *f);
int fill(struct file *f, const void *from);
unsigned long size_mul(unsigned long a, unsigned long b);
unsigned long size_add(unsigned long a, unsigned long b);
# 1 "/src/fs/fuse/fuse_i.h"
int fuse_look(struct file *f);
# 1 "/src/include/linux/iomap.h"
int iomap_go(int n, void *given);
# 1 "/src/fs/fuse/test.c"
)";

// One change of kDeclared or of the code after it, and all that is refused.
struct Listed {
  std::string_view name;
  std::string_view code;
  std::vector<std::string> refused;
  std::string_view from = {};
  std::string_view to = {};

  friend std::ostream &operator<<(std::ostream &out, const Listed &listed) {
    return out << listed.name;
  }
};

class KernelFunctionTest : public ::testing::TestWithParam<Listed> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(KernelFunctionTest, IsKnownByItsRowAlone) {
  constexpr auto kRows = std::to_array<KernelFunction>({
      {.name = "fill",
       .header = "include/linux/x.h",
       .type = "int (struct file *, const void *)",
       .does = Handling::kWritesOver,
       .clause = "copies over it"},
      {.name = "fuse_look",
       .header = "fs/fuse/fuse_i.h",
       .type = "int (struct file *)",
       .does = Handling::kReads,
       .clause = "reads it"},
      {.name = "iomap_go",
       .header = "include/linux/iomap.h",
       .type = "int (int, void *)",
       .does = Handling::kKeeps,
       .clause = "gives it back"},
      {.name = "kfree",
       .header = "include/linux/x.h",
       .type = "void (const void *)",
       .does = Handling::kFrees,
       .clause = "frees it"},
      {.name = "kzalloc",
       .header = "include/linux/x.h",
       .type = "void *(unsigned long, int)",
       .does = Handling::kMakes,
       .clause = "returns new memory"},
      {.name = "size_mul",
       .header = "include/linux/x.h",
       .type = "unsigned long (unsigned long, unsigned long)",
       .does = Handling::kReads,
       .clause = "multiplies"},
      {.name = "look",
       .header = "include/linux/x.h",
       .type = "int (struct file *)",
       .does = Handling::kReads,
       .clause = "reads it"},
  });
  const Listed &c = GetParam();
  std::string declared(kDeclared);
  if (!c.from.empty()) {
    ASSERT_EQ(absl::StrReplaceAll({{c.from, c.to}}, &declared), 1);
  }
  SyntaxGateConfig cfg = GateCfg(/*file_roots=*/true, /*wpc_slot=*/false);
  EXPECT_THAT(RunGateOn(c.code, cfg, /*track_cb=*/false, declared, kRows)
                  .refusals,
              ElementsAreArray(c.refused))
      << c.code;
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, KernelFunctionTest,
    ::testing::Values(
        Listed{.name = "AsItsRowSays",
               .code = R"(
struct target *make(struct file *f) {
  if (look(f)) return 0;
  return kzalloc(8, 0);
}
void drop(struct target *t) { kfree(t); }
int go(void) { return iomap_go(1, 0); }
struct target *sized(void) {
  return ({
    const unsigned long n = size_mul(8, 1);
    (struct target *)kzalloc(n, 0);
  });
}
int look_too(struct file *f) { return fuse_look(f); }
)",
               .refused = {}},
        // fs/fuse has it in a unit that some kernels leave out.
        Listed{.name = "DefinedInFuseWhereItsRowSays",
               .code = "int fuse_look(struct file *f) { return f->flags; }",
               .refused = {}},
        Listed{.name = "WithoutARow",
               .code = "int f(struct file *f) { return hide(f); }",
               .refused = {"fs/fuse/test.c:f: gives an object, or an address "
                           "in one, to hide of include/linux/x.h as int "
                           "(struct file *), which kernel_functions.cc does "
                           "not have; read its source and add a row:20"}},
        Listed{.name = "InAnotherHeader",
               .code = "int f(struct file *f) { return look(f); }",
               .refused = {"fs/fuse/test.c:f: calls look of "
                           "include/linux/y.h as int (struct file *), which "
                           "is not that of kernel_functions.cc:21",
                           "fs/fuse/test.c:f: gives an object, or an address "
                           "in one, to look of include/linux/y.h as int "
                           "(struct file *), which kernel_functions.cc does "
                           "not have; read its source and add a row:21"},
               .from = "int look(struct file *f);",
               .to = "# 1 \"/src/include/linux/y.h\"\n"
                     "int look(struct file *f);"},
        Listed{.name = "DeclaredAgainElsewhere",
               .code = "int look(struct file *f);"
                       "int f(struct file *f) { return look(f); }",
               .refused = {"fs/fuse/test.c:f: calls look of fs/fuse/test.c "
                           "as int (struct file *), which is not that of "
                           "kernel_functions.cc:20",
                           "fs/fuse/test.c:f: gives an object, or an address "
                           "in one, to look of fs/fuse/test.c as int (struct "
                           "file *), which kernel_functions.cc does not "
                           "have; read its source and add a row:20"}},
        Listed{.name = "FreeInAnotherHeader",
               .code = "void f(struct target *t) { kfree(t); }",
               .refused = {"fs/fuse/test.c:f: calls kfree of "
                           "include/linux/y.h as void (const void *), which "
                           "is not that of kernel_functions.cc:22",
                           "fs/fuse/test.c:f: gives an object, or an address "
                           "in one, to kfree of include/linux/y.h as void "
                           "(const void *), which kernel_functions.cc does "
                           "not have; read its source and add a row:22"},
               .from = "void kfree(const void *p);",
               .to = "# 1 \"/src/include/linux/y.h\"\n"
                     "void kfree(const void *p);\n"
                     "# 1 \"/src/include/linux/x.h\""},
        Listed{.name = "SizeFromAFunctionWithoutARow",
               .code = "struct target *f(void) {"
                       "  return ({"
                       "    const unsigned long n = size_add(8, 1);"
                       "    (struct target *)kzalloc(n, 0);"
                       "  });"
                       "}",
               .refused = {"fs/fuse/test.c:f: disallowed statement expression "
                           "on tracked type:20"}},
        Listed{.name = "OfAnotherType",
               .code = "int f(struct file *f) { return look(f); }",
               .refused = {"fs/fuse/test.c:f: calls look of "
                           "include/linux/x.h as long (struct file *), which "
                           "is not that of kernel_functions.cc:20",
                           "fs/fuse/test.c:f: gives an object, or an address "
                           "in one, to look of include/linux/x.h as long "
                           "(struct file *), which kernel_functions.cc does "
                           "not have; read its source and add a row:20"},
               .from = "int look(struct file *f);",
               .to = "long look(struct file *f);"},
        // CallKnown (references.cc) takes it for the kernel's, by its name.
        Listed{.name = "OfFuseItself",
               .code = "static void kfree(const void *p) {}",
               .refused = {"fs/fuse/test.c:kfree: has the name of a function "
                           "of kernel_functions.cc"},
               .from = "void kfree(const void *p);\n",
               .to = "\n"},
        Listed{.name = "WritesOver",
               .code = "int f(struct file *f, const void *p) {"
                       "  return fill(f, p);"
                       "}",
               .refused = {"fs/fuse/test.c:f: lets fill write over an "
                           "object:20"}},
        // 210-3: what begins as an allocator's name need not make an object.
        Listed{.name = "KmallocPrefixLaundersFilePointer",
               .code = "struct target *f(struct file *f) {"
                       "  return kmalloc_from_file(f, 1U << ___GFP_ZERO_BIT);"
                       "}",
               .refused = {"fs/fuse/test.c:f: unverified void * cast to "
                           "tracked type:20 kmalloc_from_file(f, 1U << "
                           "___GFP_ZERO_BIT)"}},
        Listed{.name = "KmallocPrefixLaundersVoidPointer",
               .code = "struct target *f(void *p) {"
                       "  return kmalloc_from_void(p, 1U << ___GFP_ZERO_BIT);"
                       "}",
               .refused = {"fs/fuse/test.c:f: unverified void * cast to "
                           "tracked type:20 kmalloc_from_void(p, 1U << "
                           "___GFP_ZERO_BIT)"}},
        Listed{.name = "IomapGivenWhatIsNotFollowed",
               .code = "int f(void *p) { return iomap_go(1, p); }",
               .refused = {"fs/fuse/test.c:f: gives iomap_go a void * that "
                           "is not followed:20"}}),
    [](const ::testing::TestParamInfo<Listed> &param) {
      return std::string(param.param.name);
    });

}  // namespace
}  // namespace dcfs

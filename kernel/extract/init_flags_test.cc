// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the kernel offers in FUSE_INIT and makes of the answer (init_flags.h),
// of a small inode.c with the shapes of the kernels' own, and of one change of
// it at a time.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/init_flags.h"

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
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace dcfs {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::HasSubstr;
using ::testing::UnorderedElementsAre;

constexpr std::string_view kTypes = R"(
typedef unsigned int u32;
typedef unsigned long u64;
#define FUSE_KERNEL_VERSION 7
#define FUSE_ASYNC_READ (1 << 0)
#define FUSE_POSIX_LOCKS (1 << 1)
#define FUSE_SPLICE_READ (1 << 9)
#define FUSE_WRITEBACK_CACHE (1 << 16)
#define FUSE_MAX_PAGES (1 << 22)
#define FUSE_INIT_EXT (1 << 30)
#define FUSE_PASSTHROUGH (1UL << 37)
#define FUSE_OVER_IO_URING (1UL << 41)
#define HZ 250
#define NOIDMAP 0x2000
#define min(a, b) ({ typeof(a) x_ = (a); typeof(a) y_ = (b); x_ < y_ ? x_ : y_; })
#define store_release(p, v) (*(volatile typeof(*p) *)&(*p) = (v))
#define assert_that(c) do { if (!(c)) fail(); } while (0)
_Noreturn void fail(void);
void look(void *p);
struct lim { unsigned deepest; };
struct box { struct lim more[2]; struct lim lim; };
struct box *spare(void);
void *alloc(unsigned size);
_Bool capable(int what);
void set_bit(long nr, volatile unsigned long *addr);
_Bool test_bit(long nr, const volatile unsigned long *addr);
static inline _Bool has(u64 flags, u64 flag) { return (flags & flag) != 0; }
struct fuse_init_in { u32 major; u32 flags; u32 flags2; };
struct fuse_init_out {
  u32 major; u32 minor; u32 max_readahead; u32 flags; u32 max_write;
  u32 flags2; u32 depth; u32 max_pages;
};
struct super_block { unsigned long s_iflags; const void *s_op; };
struct fuse_conn {
  unsigned conn_error:1; unsigned async_read:1; unsigned no_lock:1;
  unsigned writeback_cache:1; unsigned passthrough:1; unsigned io_uring:1;
  unsigned is_virtiofs:1; unsigned old:1; unsigned deep:1; unsigned dirty:1; unsigned max_write; unsigned max_pages;
  unsigned limit; unsigned timeout; unsigned least; int initialized; void *ring;
  unsigned long bits;
  struct super_block *sb;
  struct box box; union { struct { unsigned low; }; unsigned high; };
};
struct fuse_init_args { struct fuse_init_in in; struct fuse_init_out out; };
struct param { unsigned pages; _Bool ring; };
)";

constexpr std::string_view kOffers = R"(
static _Bool enable_uring;
int unread;
_Bool uring_enabled(void) { return enable_uring; }
void fuse_send_init(struct fuse_conn *fc, struct fuse_init_args *ia) {
  u64 flags = FUSE_ASYNC_READ | FUSE_POSIX_LOCKS | FUSE_SPLICE_READ |
              FUSE_INIT_EXT;
  if (!fc->is_virtiofs) flags |= FUSE_PASSTHROUGH;
  if (uring_enabled()) flags |= FUSE_OVER_IO_URING;
  if (unread & FUSE_WRITEBACK_CACHE) look(fc);
  ia->in.flags = flags;
  ia->in.flags2 = flags >> 32;
}
)";

constexpr std::string_view kTakes = R"(
static unsigned max_user;
static const int export_ops;
static void limit_it(unsigned *limit) { if (*limit == 0) *limit = 9; }
static void set_pages(struct fuse_conn *fc, struct param *p) {
  fc->max_pages = p->pages;
  if (p->ring && alloc(*(unsigned *)p)) fc->io_uring = 1;
  store_release(&fc->initialized, 1);
}
void process_init_reply(struct fuse_conn *fc, struct fuse_init_out *arg,
                        int error) {
  _Bool ok = 1;
  _Bool ring = 0;
  __attribute__((cleanup(look))) int held = 0;
  int seen[2];
  seen[error] = 1;
  _Static_assert(sizeof(seen) == 8, "a string that has no type");
  unsigned long own = 0, *bits = &own;
  set_bit(1, &own);
  set_bit(2, bits);
  if (test_bit(3, &fc->bits)) look(bits);
  __asm__("" : : "r"(ok));
  if (__builtin_expect(error, 0) || arg->major != FUSE_KERNEL_VERSION) {
    ok = 0;
  } else {
    if (arg->minor >= 6) {
      u64 flags = arg->flags;
      if (flags & FUSE_INIT_EXT) flags |= (u64)arg->flags2 << 32;
      if (flags & FUSE_ASYNC_READ) fc->async_read = 1;
      if (!(flags & FUSE_POSIX_LOCKS)) fc->no_lock = 1;
      if (flags & FUSE_WRITEBACK_CACHE) fc->writeback_cache = 1;
      if (flags & FUSE_PASSTHROUGH && arg->depth > 0 && arg->depth <= 2 &&
          !(flags & FUSE_WRITEBACK_CACHE)) {
        fc->passthrough = 1;
        fc->sb->s_iflags &= ~NOIDMAP;
        fc->sb->s_op = &export_ops;
      }
      if (flags & FUSE_OVER_IO_URING && enable_uring) ring = 1;
      if (flags & FUSE_MAX_PAGES && !arg->max_pages) ok = 0;
    } else {
      fc->no_lock = 1;
    }
    limit_it(&max_user);
    fc->max_write = arg->max_write;
    if (!capable(21) && fc->max_write > max_user) fc->max_write = max_user;
    fc->timeout = (u64)arg->max_readahead * HZ;
    unsigned seconds = 2;
    fc->least = seconds * HZ;
    fc->old = !arg->depth;
    if (arg->depth & 4) fc->deep = 1;
    if (fc->writeback_cache) fc->dirty = 1;
    assert_that(arg->minor);
    struct param p = { .pages = min(fc->limit, arg->max_pages), .ring = ring };
    set_pages(fc, &p);
    fc->ring = alloc(16);
  }
  if (!ok) fc->conn_error = 1;
}
int fuse_readahead(struct fuse_conn *fc) { return fc->async_read; }
)";

std::vector<std::string> RowsOf(std::string_view text) {
  auto files = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(text, {"-std=gnu11"}, "fs/fuse/inode.c", files);
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return InitRows("k", contexts, "");
}

std::string Code() { return absl::StrCat(kTypes, kOffers, kTakes); }

// The rows of the small file with `to` for `from`.
std::vector<std::string> RowsWith(std::string_view from, std::string_view to) {
  std::string code = Code();
  std::string changed = absl::StrReplaceAll(code, {{from, to}});
  return changed == code
             ? std::vector{absl::StrCat("nothing is changed: ", from)}
             : RowsOf(changed);
}

// A row for each flag, field and value, and none for what is not of the answer:
// a setting that is brought within its bounds, memory that is had.
TEST(InitFlagsTest, EachFlagAndField) {
  constexpr std::string_view kSends =
      "k init offers fs/fuse/inode.c:fuse_send_init | ";
  constexpr std::string_view kSets =
      "k init sets fs/fuse/inode.c:process_init_reply | ";
  constexpr std::string_view kPasses =
      "!FUSE_WRITEBACK_CACHE && FUSE_INIT_EXT && FUSE_PASSTHROUGH && "
      "fuse_init_out.depth && fuse_init_out.depth <= 2 && "
      "fuse_init_out.minor >= 6";
  EXPECT_THAT(
      RowsOf(Code()),
      UnorderedElementsAre(
          "k init asked fuse_conn.async_read | "
          "by=fs/fuse/inode.c:fuse_readahead",
          "k init asked fuse_conn.initialized | by=fs/fuse/inode.c:set_pages",
          "k init ignores fs/fuse/inode.c:process_init_reply | "
          "FUSE_SPLICE_READ",
          absl::StrCat(kSends, "FUSE_ASYNC_READ | always"),
          absl::StrCat(kSends, "FUSE_INIT_EXT | always"),
          absl::StrCat(kSends, "FUSE_OVER_IO_URING | if enable_uring"),
          absl::StrCat(kSends, "FUSE_PASSTHROUGH | if !fuse_conn.is_virtiofs"),
          absl::StrCat(kSends, "FUSE_POSIX_LOCKS | always"),
          absl::StrCat(kSends, "FUSE_SPLICE_READ | always"),
          absl::StrCat(kSets,
                       "fuse_conn.async_read=1 | if FUSE_ASYNC_READ && "
                       "fuse_init_out.minor >= 6"),
          absl::StrCat(
              kSets,
              "fuse_conn.conn_error=1 | if (!fuse_init_out.max_pages && "
              "FUSE_MAX_PAGES && fuse_init_out.minor >= 6) || (error) || "
              "(fuse_init_out.major != FUSE_KERNEL_VERSION)"),
          absl::StrCat(kSets, "fuse_conn.initialized=1 | always"),
          absl::StrCat(
              kSets,
              "fuse_conn.io_uring=1 | if FUSE_INIT_EXT && "
              "FUSE_OVER_IO_URING && alloc(*(unsigned *)p) && enable_uring && "
              "fuse_init_out.minor >= 6"),
          absl::StrCat(
              kSets,
              "fuse_conn.max_pages=fuse_conn.limit | if fuse_conn.limit "
              "< fuse_init_out.max_pages"),
          absl::StrCat(kSets,
                       "fuse_conn.max_pages=fuse_init_out.max_pages | if "
                       "fuse_conn.limit >= fuse_init_out.max_pages"),
          absl::StrCat(
              kSets,
              "fuse_conn.max_write=fuse_init_out.max_write | if "
              "(fuse_init_out.max_write <= max_user) || (capable(21))"),
          absl::StrCat(kSets,
                       "fuse_conn.max_write=max_user | if !capable(21) && "
                       "fuse_init_out.max_write > max_user"),
          absl::StrCat(kSets,
                       "fuse_conn.no_lock=1 | if (!FUSE_POSIX_LOCKS) || "
                       "(fuse_init_out.minor < 6)"),
          absl::StrCat(
              kSets,
              "fuse_conn.timeout=narrow (fuse_init_out.max_readahead * HZ) | "
              "always"),
          absl::StrCat(
              kSets,
              "fuse_conn.writeback_cache=1 | if FUSE_WRITEBACK_CACHE && "
              "fuse_init_out.minor >= 6"),
          absl::StrCat(kSets, "fuse_conn.passthrough=1 | if ", kPasses),
          absl::StrCat(
              kSets,
              "super_block.s_iflags=super_block.s_iflags & ~NOIDMAP | if ",
              kPasses),
          absl::StrCat(kSets, "fuse_conn.least=2 * HZ | always"),
          absl::StrCat(kSets, "fuse_conn.old=!fuse_init_out.depth | always"),
          absl::StrCat(kSets, "fuse_conn.deep=1 | if fuse_init_out.depth & 4"),
          absl::StrCat(
              kSets,
              "fuse_conn.dirty=1 | if (FUSE_WRITEBACK_CACHE && "
              "fuse_init_out.minor >= 6) || (fuse_conn.writeback_cache)"),
          absl::StrCat(kSets, "super_block.s_op=&export_ops | if ", kPasses)));
}

// As arm64 writes it (arch/arm64/include/asm/barrier.h).
constexpr std::string_view kReleased = R"(
#define smp_store_release(p, v) do { \
  typeof(p) __p = (p); \
  union { typeof(*p) __val; char __c[1]; } __u = { .__val = (v) }; \
  switch (sizeof(*p)) { \
  case 1: \
    __asm__ volatile("stlrb %1, %0" : "=m"(*__p) \
        : "r"(*(unsigned char *)__u.__c) : "memory"); \
    break; \
  case 4: \
    __asm__ volatile("stlr %1, %0" : "=m"(*__p) \
        : "r"(*(unsigned *)__u.__c) : "memory"); \
    break; \
  case 8: \
    __asm__ volatile("stlr %1, %0" : "=m"(*__p) \
        : "r"(*(unsigned long *)__u.__c) : "memory"); \
    break; \
  } \
} while (0)
static void set_pages()";

TEST(InitFlagsTest, AStoreByAssembly) {
  std::string code = absl::StrReplaceAll(
      Code(), {{"static void set_pages(", kReleased},
               {"  store_release(&", "  smp_store_release(&"}});
  EXPECT_EQ(RowsOf(code), RowsOf(Code()));
}

// dev_uring.c's `smp_store_release(&fch->ring, ring)`: it says that there is a
// ring, as x86-64 stores it and as arm64 does.
TEST(InitFlagsTest, APointerThatIsReleasedHasARowOnEachArchitecture) {
  for (std::string_view release :
       {std::string_view(
            "#define smp_store_release(p, v) do { *(volatile typeof(*p) *)(p) ="
            " (v); } while (0)\nstatic void set_pages("),
        kReleased}) {
    std::string code = absl::StrReplaceAll(
        Code(), {{"static void set_pages(", release},
                 {"    fc->ring = alloc(16);\n",
                  "    if (arg->depth & 8) {\n"
                  "      void *ring = alloc(16);\n"
                  "      smp_store_release(&fc->ring, ring);\n"
                  "    }\n"}});
    EXPECT_THAT(RowsOf(code),
                Contains(HasSubstr("fuse_conn.ring=alloc(16) | if "
                                   "fuse_init_out.depth & 8")))
        << release;
  }
}

TEST(InitFlagsTest, ALoopThatCounts) {
  EXPECT_EQ(RowsWith("fc->ring = alloc(16);",
                     "for (int i = 0; i < 3; i++) look(fc);"),
            RowsOf(Code()));
}

TEST(InitFlagsTest, WhatIsNotKnownIsRefused) {
  struct Case {
    std::string_view from;
    std::string_view to;
    std::string_view why;
  };
  for (const auto &[from, to, why] : std::vector<Case>{
           {.from = "ia->in.flags = flags;",
            .to = "ia->in.flags = *(int *)ia;",
            .why = "fuse_init_in.flags: it stores what is not known"},
           {.from = "fc->async_read = 1;",
            .to = "fc->async_read = *(int *)arg;",
            .why = "fuse_conn.async_read: it stores what is not known"},
           {.from = "if (flags & FUSE_ASYNC_READ)",
            .to = "if (*(int *)arg)",
            .why = "fuse_conn.async_read: nothing says when it is stored in"},
           {.from = "if (flags & FUSE_ASYNC_READ)",
            .to = "if (*(int *)arg > 3)",
            .why = "fuse_conn.async_read: nothing says when it is stored in"},
           {.from = "if (flags & FUSE_ASYNC_READ)",
            .to = "if (capable(*(int *)arg))",
            .why = "fuse_conn.async_read: nothing says when it is stored in"},
           {.from = "fc->async_read = 1;",
            .to =
                "*arg = *(struct fuse_init_out *)fc->ring; fc->async_read = 1;",
            .why = "it stores a whole struct: *arg"},
           {.from = "limit_it(&max_user);",
            .to = "limit_it(&fc->max_write);",
            .why = "it stores where is not known: *limit"},
           {.from = "uring_enabled(void) { return enable_uring; }",
            .to = "uring_enabled(void) { return enable_uring || "
                  "uring_enabled(); }",
            .why = "it calls uring_enabled, which calls it"},
           {.from = "if (uring_enabled())",
            .to = "enable_uring = 1; if (uring_enabled())",
            .why = "it changes `enable_uring`, which it asks too"},
           {.from = "if (uring_enabled())",
            .to = "if (*(int *)ia)",
            .why = "FUSE_OVER_IO_URING: nothing says when it is offered"},
           {.from = "fc->max_write = arg->max_write;",
            .to = "unsigned *at = &max_user; at = &fc->max_write; *at = 1;",
            .why = "it stores where is not known: *at"},
           {.from = "fc->max_write = arg->max_write;",
            .to = R"(__asm__("" : "=m"(fc->max_write));)",
            .why = "fuse_conn.max_write: it stores what is not known"},
           {.from = "fc->least = seconds * HZ;",
            .to = "fc->least++;",
            .why = "fuse_conn.least: it stores what is not known"},
           {.from = "fc->ring = alloc(16);",
            .to = "for (;;) look(fc);",
            .why = "it has a loop that no path leaves"},
           {.from = "fc->ring = alloc(16);",
            .to = "fc->box.lim.deepest = arg->minor; fc->box = *spare();",
            .why = "it stores a whole struct: fc->box"},
           {.from = "fc->ring = alloc(16);",
            .to = "fc->low = arg->minor; fc->high = 1;",
            .why = "it stores in a union: "},
           {.from = "fc->least = seconds * HZ;",
            .to = "look(&fc->least); if (fc->least) fc->deep = 1;",
            .why = "it gives `fuse_conn.least` to look"},
           {.from = "if (!(flags & FUSE_POSIX_LOCKS)) fc->no_lock = 1;",
            .to = "if (!has(flags, FUSE_POSIX_LOCKS)) fc->no_lock = 1;",
            .why = "FUSE_POSIX_LOCKS: it is named in no operation on bits"},
           {.from = "fc->least = seconds * HZ;",
            .to = "set_bit(3, &fc->bits);",
            .why = "fuse_conn.bits: a bit of it is changed by a function of "
                   "bitops.h"},
           {.from = "limit_it(&max_user);",
            .to = "max_user = 9;",
            .why = "it changes `max_user`, which it asks too"},
           {.from = "ia->in.flags = flags;",
            .to = "flags |= 1UL << 45; ia->in.flags = flags;",
            .why = "it offers a flag that it gives no name of FUSE_"},
           {.from = "ia->in.flags = flags;",
            .to = "ia->in.flags = flags + 4096;",
            .why = "it offers a flag that it gives no name of FUSE_"},
       }) {
    EXPECT_THAT(
        RowsWith(from, to),
        Contains(AllOf(HasSubstr(" not derived: FUSE_INIT: "), HasSubstr(why))))
        << to;
  }
}

}  // namespace
}  // namespace dcfs

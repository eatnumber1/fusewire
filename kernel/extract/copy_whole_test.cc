// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Whether the copies of a number of bytes copy all of them (copy_whole.h), of a
// small dev.c with the shapes of the kernels' own, and of one change of it at a
// time.
#include "kernel/extract/copy_whole.h"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/read_functions.h"

namespace dcfs {
namespace {

using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;

constexpr std::string_view kTypes = R"(
typedef unsigned long size_t;
void *memcpy(void *to, const void *from, size_t n);
int ask(void);
void look(void *p);
struct page { unsigned long flags; };
struct folio { struct page page; };
void *kmap_local_page(struct page *page);
void __kunmap_local(const void *address);
void flush_dcache_folio(struct folio *folio);
void put_page(struct page *page);
struct page *_compound_head(struct page *page);
void set_bit(long bit, unsigned long *flags);
void folio_put(struct folio *folio);
_Bool folio_get_checked(struct folio *folio);
_Bool _test_bit(long bit, const unsigned long *flags);
void *kmap_local_folio(struct folio *folio, size_t offset);
# 1 "/src/include/linux/highmem.h"
static inline _Bool folio_test_highmem(struct folio *folio) { return 0; }
# 1 "/src/fs/fuse/dev.c"
size_t folio_size(struct folio *folio);
void folio_get(struct folio *folio);
void folio_zero_range(struct folio *folio, size_t start, size_t length);
void folio_zero_segments(struct folio *folio, size_t start1, size_t end1,
                         size_t start2, size_t end2);
struct fuse_args { unsigned opcode; _Bool user_pages; };
struct fuse_folio_desc { unsigned length; unsigned offset; };
struct fuse_args_pages {
  struct fuse_args args; struct folio **folios; struct fuse_folio_desc *descs;
  unsigned num_folios;
};
struct fuse_req { struct fuse_args *args; unsigned long flags; };
struct pipe_buffer { struct page *page; unsigned offset, len; };
struct fuse_copy_state {
  struct fuse_req *req; void *iter; struct pipe_buffer *pipebufs;
  struct pipe_buffer *currbuf;
  unsigned long nr_segs; struct page *pg; unsigned len; unsigned offset;
  _Bool write:1; _Bool move_folios:1; _Bool is_uring:1; _Bool skip_folio_copy:1;
  struct { unsigned copied_sz; } ring;
};
)";

// v7.3's.
constexpr std::string_view kCopies = R"(
static int lock_request(struct fuse_req *req) {
  int err = 0;
  if (req) {
    if (_test_bit(1, &req->flags)) err = -2;
  }
  return err;
}
void fuse_copy_finish(struct fuse_copy_state *cs) {
  if (cs->currbuf) {
    struct pipe_buffer *buf = cs->currbuf;
    if (cs->write) buf->len = 4096 - cs->len;
    cs->currbuf = ((void *)0);
  } else if (cs->pg) {
    put_page(cs->pg);
  }
  cs->pg = ((void *)0);
}
static int fuse_copy_fill(struct fuse_copy_state *cs) {
  if (ask()) return -5;
  cs->len = ask(); cs->offset = ask(); cs->pg = ((void *)0);
  return lock_request(cs->req);
}
static int fuse_copy_do(struct fuse_copy_state *cs, void **val, unsigned *size) {
  unsigned ncpy = ({ __auto_type x = *size; __auto_type y = cs->len;
                     x < y ? x : y; });
  if (val) {
    void *pgaddr = kmap_local_page(cs->pg);
    void *buf = pgaddr + cs->offset;
    if (cs->write)
      memcpy(buf, *val, ncpy);
    else
      memcpy(*val, buf, ncpy);
    __kunmap_local(pgaddr);
    *val += ncpy;
  }
  *size -= ncpy;
  cs->len -= ncpy;
  cs->offset += ncpy;
  if (cs->is_uring) cs->ring.copied_sz += ncpy;
  return ncpy;
}
static int fuse_try_move_folio(struct fuse_copy_state *cs, struct folio **foliop) {
  return ask();
}
static int fuse_ref_folio(struct fuse_copy_state *cs, struct folio *folio,
                          unsigned offset, unsigned count) {
  struct pipe_buffer *buf;
  if (cs->nr_segs >= 16) return -5;
  if (!folio_get_checked(folio)) return -14;
  fuse_copy_finish(cs);
  buf = cs->pipebufs;
  buf->page = &folio->page;
  buf->offset = offset;
  buf->len = count;
  cs->pipebufs++;
  cs->nr_segs++;
  cs->len = 0;
  return lock_request(cs->req);
}
int fuse_copy_folio(struct fuse_copy_state *cs, struct folio **foliop,
                    unsigned offset, unsigned count) {
  int err;
  struct folio *folio = *foliop;
  while (!cs->skip_folio_copy && count) {
    if (cs->write && cs->pipebufs && folio) {
      if (cs->req->args->user_pages) {
        err = fuse_copy_fill(cs);
        if (err) return err;
      } else {
        return fuse_ref_folio(cs, folio, offset, count);
      }
    } else if (!cs->len) {
      if (cs->move_folios && folio && offset == 0 && count == folio_size(folio)) {
        err = fuse_try_move_folio(cs, foliop);
        if (err <= 0) return err;
      } else {
        err = fuse_copy_fill(cs);
        if (err) return err;
      }
    }
    if (folio) {
      void *mapaddr = kmap_local_folio(folio, offset);
      void *buf = mapaddr;
      unsigned copy = count;
      unsigned bytes_copied;
      if (folio_test_highmem(folio) && count > 4096 - (offset & 4095))
        copy = 4096 - (offset & 4095);
      bytes_copied = fuse_copy_do(cs, &buf, &copy);
      __kunmap_local(mapaddr);
      offset += bytes_copied;
      count -= bytes_copied;
    } else {
      offset += fuse_copy_do(cs, ((void *)0), &count);
    }
  }
  if (folio && !cs->write) flush_dcache_folio(folio);
  return 0;
}
static int fuse_copy_folios(struct fuse_copy_state *cs, unsigned nbytes,
                            int zeroing) {
  unsigned i;
  struct fuse_req *req = cs->req;
  struct fuse_args_pages *ap = (struct fuse_args_pages *)(
      (char *)req->args - __builtin_offsetof(struct fuse_args_pages, args));
  for (i = 0; i < ap->num_folios && (nbytes || zeroing); i++) {
    int err;
    struct folio *folio = ap->folios[i];
    unsigned offset = ap->descs[i].offset;
    unsigned length = ap->descs[i].length;
    unsigned count = ({ __auto_type x = nbytes; __auto_type y = length;
                        x < y ? x : y; });
    if (folio && zeroing && count < length)
      folio_zero_range(folio, offset + count, length - count);
    err = fuse_copy_folio(cs, &ap->folios[i], offset, count);
    if (err) return err;
    nbytes -= count;
  }
  return 0;
}
int fuse_copy_one(struct fuse_copy_state *cs, void *val, unsigned size) {
  while (size) {
    if (!cs->len) {
      int err = fuse_copy_fill(cs);
      if (err) return err;
    }
    fuse_copy_do(cs, &val, &size);
  }
  return 0;
}
)";

constexpr std::string_view kOneRow =
    "k whole fs/fuse/dev.c:fuse_copy_one | all of its bytes, in order, or "
    "fails";
constexpr std::string_view kPageSays =
    " | all of its bytes from its offset, in order, or the pipe is given them, "
    "or fails";
constexpr std::string_view kPagesSays =
    " | of each page, in order, from its offset, its length or what is left, "
    "until no byte or page is, or fails";

WholeCopies Found(std::string_view code, std::string_view types = kTypes) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit = ParseUnit(
      absl::StrCat(types, code), {"-std=gnu11"}, "/src/fs/fuse/dev.c");
  if (!unit.ok()) {
    return {.rows = {unit.status().ToString()}};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  return FollowWholeCopies("k", contexts, "/src");
}

// `text` with its one `from` made `to`.
std::string With(std::string_view text, std::string_view from,
                 std::string_view to) {
  std::string changed(text);
  EXPECT_EQ(absl::StrReplaceAll({{from, to}}, &changed), 1) << from;
  return changed;
}

// Changes of kCopies, one at a time: what, to what, and why that is refused.
using Changes = std::vector<
    std::tuple<std::string_view, std::string_view, std::string_view>>;

// Each is refused in the row of `function`, and what it copies for.
void ExpectRefused(std::string_view function, const Changes &changes) {
  for (const auto &[from, to, why] : changes) {
    WholeCopies found = Found(With(kCopies, from, to));
    EXPECT_THAT(
        found.rows,
        Contains(HasSubstr(absl::StrCat(
            function, " not derived: whether it copies all it is told to: "))))
        << from << " -> " << to;
    EXPECT_THAT(found.rows, Contains(HasSubstr(why))) << from << " -> " << to;
  }
}

TEST(CopyWholeTest, EachCopiesAllOfIt) {
  using Does = ReadFunction::Does;
  WholeCopies found = Found(kCopies);
  EXPECT_THAT(found.rows,
              ElementsAre(kOneRow,
                          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_folio",
                                       kPageSays, "; skip_folio_copy: none"),
                          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_folios",
                                       kPagesSays)));
  std::vector<std::tuple<std::string, Does, std::optional<unsigned>>> functions;
  for (const auto &[name, f] : found.functions) {
    functions.emplace_back(name, f.does, f.bytes);
  }
  EXPECT_THAT(
      functions,
      ElementsAre(std::tuple("fuse_copy_do", Does::kCopier, 1U),
                  std::tuple("fuse_copy_folio", Does::kCopier, 1U),
                  std::tuple("fuse_copy_folios", Does::kInside, std::nullopt),
                  std::tuple("fuse_copy_one", Does::kInside, std::nullopt),
                  std::tuple("fuse_ref_folio", Does::kCopier, 1U)));
}

// v6.16's to v7.1's clears what is left of a page where it copies the page.
TEST(CopyWholeTest, APageMayBeClearedWhereItIsCopied) {
  std::string code = With(kCopies, "!cs->skip_folio_copy && count", "count");
  code = With(code, "  if (!folio_get_checked(folio)) return -14;\n",
              "  folio_get(folio);\n");
  code = With(code,
              "                    unsigned offset, unsigned count) {\n"
              "  int err;\n"
              "  struct folio *folio = *foliop;\n",
              "                    unsigned offset, unsigned count, "
              "int zeroing) {\n"
              "  int err;\n"
              "  struct folio *folio = *foliop;\n"
              "  size_t size;\n"
              "  if (folio) {\n"
              "    size = folio_size(folio);\n"
              "    if (zeroing && count < size) folio_zero_range(folio, 0, "
              "size);\n"
              "  }\n");
  code = With(code, "count == folio_size(folio)", "count == size");
  code =
      With(code,
           "    if (folio && zeroing && count < length)\n"
           "      folio_zero_range(folio, offset + count, length - count);\n",
           "");
  code = With(code, "&ap->folios[i], offset, count)",
              "&ap->folios[i], offset, count, zeroing)");
  EXPECT_THAT(
      Found(code, With(kTypes, " _Bool skip_folio_copy:1;", "")).rows,
      ElementsAre(
          kOneRow,
          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_folio", kPageSays),
          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_folios", kPagesSays)));
}

// v7.3's leaves out a page that has its bytes, and clears what is around them.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(CopyWholeTest, AroundAPageThatIsLeftOutMayBeCleared) {
  std::string code =
      With(kCopies,
           "                    unsigned offset, unsigned count) "
           "{\n"
           "  int err;\n"
           "  struct folio *folio = *foliop;\n",
           R"(  unsigned offset, unsigned count, int zeroing) {
  int err;
  struct folio *folio = *foliop;
  size_t size;
  if (folio) {
    size = folio_size(folio);
    if (zeroing && count < size) {
      if (cs->skip_folio_copy)
        folio_zero_segments(folio, 0, offset, offset + count, size);
      else
        folio_zero_range(folio, 0, size);
    }
  }
)");
  code = With(code, "&ap->folios[i], offset, count)",
              "&ap->folios[i], offset, count, zeroing)");
  code =
      With(code,
           "    if (folio && zeroing && count < length)\n"
           "      folio_zero_range(folio, offset + count, length - count);\n",
           "");
  EXPECT_THAT(Found(code).rows,
              ElementsAre(kOneRow,
                          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_folio",
                                       kPageSays, "; skip_folio_copy: none"),
                          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_folios",
                                       kPagesSays)));
  constexpr std::string_view kParts =
      "(folio, 0, offset, offset + count, size)";
  for (const auto &[from, to] :
       std::to_array<std::pair<std::string_view, std::string_view>>(
           {{"if (cs->skip_folio_copy)", "if (0)"},
            {"if (cs->skip_folio_copy)", "if (1)"},
            {"if (zeroing && count",
             "if ((zeroing || cs->skip_folio_copy) && count"},
            {kParts, "(0, 0, offset, offset + count, size)"},
            {kParts, "(folio, offset, offset, offset + count, size)"},
            {kParts, "(folio, 0, count, offset + count, size)"},
            {kParts, "(folio, 0, offset, offset, size)"},
            {kParts, "(folio, 0, offset, offset + size, size)"},
            {"folio_zero_range(folio, 0, size)",
             "folio_zero_range(0, 0, size)"}})) {
    EXPECT_THAT(Found(With(code, from, to)).rows,
                Contains(HasSubstr("which may change what it is given")))
        << from << " -> " << to;
  }
}

// v6.12 has pages, and folios beside them, and gives a page by a variable.
TEST(CopyWholeTest, PagesAreCopiedAsFoliosAre) {
  std::string types =
      With(kTypes, "struct folio **folios; struct fuse_folio_desc *descs;\n",
           "union { struct { struct page **pages; struct fuse_folio_desc "
           "*descs; unsigned num_pages; };"
           " struct { struct folio **folios; struct fuse_folio_desc "
           "*folio_descs; unsigned num_folios; }; }; _Bool uses_folios;\n");
  types = With(types, "  unsigned num_folios;\n};\nstruct fuse_req",
               "};\nstruct fuse_req");
  types = With(types, " _Bool skip_folio_copy:1;", "");
  std::string code(kCopies);
  code = With(code, "!cs->skip_folio_copy && count", "count");
  code = With(code,
              "      void *mapaddr = kmap_local_folio(folio, offset);\n"
              "      void *buf = mapaddr;\n",
              "      void *mapaddr = kmap_local_page(folio);\n"
              "      void *buf = mapaddr + offset;\n");
  code = With(code, "&folio->page", "folio");
  absl::StrReplaceAll(
      {{"struct folio *folio, ", "struct page *folio, "},
       {"struct folio *folio,\n", "struct page *folio,\n"},
       {"struct folio *folio = *foliop", "struct page *folio = *foliop"},
       {"struct folio **foliop", "struct page **foliop"},
       {"fuse_copy_folio(", "fuse_copy_page("},
       {"fuse_copy_folios(", "fuse_copy_pages("}},
      &code);
  code =
      With(code, "  for (i = 0; i < ap->num_folios",
           "  if (ap->uses_folios) {\n"
           "    for (i = 0; i < ap->num_folios && (nbytes || zeroing); i++) {\n"
           "      unsigned offset = ap->folio_descs[i].offset;\n"
           "      unsigned length = ap->folio_descs[i].length;\n"
           "      unsigned count = nbytes < length ? nbytes : length;\n"
           "      struct page *orig, *page;\n"
           "      orig = page = &ap->folios[i]->page;\n"
           "      int err = fuse_copy_page(cs, &page, offset, count);\n"
           "      if (err) return err;\n"
           "      nbytes -= count;\n"
           "      if (page != orig) ap->folios[i] = (void *)page;\n"
           "    }\n"
           "    return 0;\n"
           "  }\n"
           "  for (i = 0; i < ap->num_pages");
  code = With(code, "    struct folio *folio = ap->folios[i];\n",
              "    struct page *folio = ap->pages[i];\n");
  code = With(code, "&ap->folios[i], offset", "&ap->pages[i], offset");
  EXPECT_THAT(
      Found(code, types).rows,
      ElementsAre(
          kOneRow,
          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_page", kPageSays),
          absl::StrCat("k whole fs/fuse/dev.c:fuse_copy_pages", kPagesSays)));
  EXPECT_THAT(Found(With(code, "fuse_copy_page(cs, &page, offset",
                         "fuse_copy_page(cs, &ap->pages[0], offset"),
                    types)
                  .rows,
              Contains(HasSubstr("fuse_copy_pages not derived")));
}

TEST(CopyWholeTest, AKernelWithNoneHasNoRow) {
  WholeCopies found = Found("");
  EXPECT_THAT(found.rows, IsEmpty());
  EXPECT_THAT(found.functions, IsEmpty());
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(CopyWholeTest, AFunctionThatIsNotThereIsRefused) {
  for (const auto &[name, why] :
       std::vector<std::pair<std::string, std::string>>{
           {"fuse_copy_one", "no function is fuse_copy_one"},
           {"fuse_copy_folio",
            "no function is fuse_copy_page or "
            "fuse_copy_folio"}}) {
    std::string code(kCopies);
    absl::StrReplaceAll({{absl::StrCat(name, "("), "other("}}, &code);
    EXPECT_THAT(Found(code).rows,
                Contains(absl::StrCat("k fs/fuse/dev.c not derived: whether it "
                                      "copies all it is told to: ",
                                      why)))
        << name;
  }
}

TEST(CopyWholeTest, SomeThatIsLeftIsRefused) {
  constexpr std::string_view kLeft = "it may return 0 with some left";
  ExpectRefused("fuse_copy_one",
                {{"  while (size) {", "  if (size) {", kLeft},
                 {"  while (size) {", "  while (size > 1) {", kLeft},
                 {"      if (err) return err;\n    }\n    fuse_copy_do",
                  "      if (err) return 0;\n    }\n    fuse_copy_do", kLeft},
                 {"  *size -= ncpy;", "  *size = 0;", kLeft},
                 {"  *size -= ncpy;", "  *size -= ncpy + 1;",
                  "what is not the next that is left"}});
  ExpectRefused("fuse_copy_folio",
                {{"  while (!cs->skip_folio_copy && count) {",
                  "  if (!cs->skip_folio_copy && count) {", kLeft},
                 {"      count -= bytes_copied;", "      count = 0;", kLeft},
                 {"        return fuse_ref_folio(cs, folio, offset, count);",
                  "        return 0;", kLeft},
                 {"  if (cs->nr_segs >= 16) return -5;",
                  "  if (cs->nr_segs >= 16) return 0;", kLeft}});
  ExpectRefused(
      "fuse_copy_folios",
      {{"i < ap->num_folios", "i < 1", kLeft},
       {"i < ap->num_folios", "i + 1 < ap->num_folios", kLeft},
       {"    if (err) return err;\n    nbytes", "    nbytes", kLeft}});
}

TEST(CopyWholeTest, OtherBytesThanTheNextAreRefused) {
  constexpr std::string_view kNext = "what is not the next that is left";
  constexpr std::string_view kMore = "that may be more than are left";
  constexpr std::string_view kPart = "it does not copy each page's part";
  ExpectRefused(
      "fuse_copy_one",
      {{"    *val += ncpy;\n", "", kNext},
       {"memcpy(buf, *val, ncpy);", "memcpy(buf, *val + 1, ncpy);", kNext},
       {"memcpy(buf, *val, ncpy);",
        "{ memcpy(buf, *val, ncpy); memcpy(buf, *val, ncpy); }", kNext},
       {"if (cs->write)\n", "if (!cs->write)\n", kNext},
       {"      memcpy(*val, buf, ncpy);", "      ;", ""},
       {"x = *size; __auto_type y = cs->len;",
        "x = cs->len; __auto_type y = x;", kMore},
       {"memcpy(buf, *val, ncpy);", "memcpy(buf, *val, ncpy - 1);", kMore},
       {"y = cs->len;\n                     x < y",
        "y = cs->len;\n                     x > y", kMore},
       {"y = cs->len;\n                     x < y",
        "y = cs->len;\n                     (int)x < (int)y", kMore}});
  ExpectRefused(
      "fuse_copy_folio",
      {{"kmap_local_folio(folio, offset)", "kmap_local_folio(folio, 0)", kNext},
       {"      offset += bytes_copied;\n", "", kNext},
       {"copy = count;", "copy = count - 1;", kMore},
       {"*folio = *foliop;", "*folio = foliop[1];", ""}});
  ExpectRefused(
      "fuse_copy_folios",
      {{"for (i = 0;", "for (i = 1;", "it may return 0"},
       {"i++) {\n    int err;", "i += 2) {\n    int err;", "it may return 0"},
       {"    nbytes -= count;\n", "", kPart},
       {"count = ({ __auto_type x = nbytes;", "count = ({ __auto_type x = 8u;",
        kPart},
       {"y = length;\n                        x < y ? x : y;",
        "y = length;\n                        x;", kPart},
       {"y = length;\n                        x < y ? x : y;",
        "y = length;\n                        y;", kPart},
       {"ap->descs[i].offset", "ap->descs[0].offset", kPart},
       {"ap->descs[i].offset", "ap->descs[i].offset + 1", kPart},
       {"ap->descs[i].offset", "ap->descs[i].length", kPart},
       {"ap->descs[i].offset", "*(unsigned *)&ap->descs[i]", kPart},
       {"ap->descs[i].offset",
        "((struct fuse_folio_desc *)&ap->folios[i])->offset", kPart},
       {"&ap->folios[i], offset", "&ap->folios[0], offset", kPart},
       {"&ap->folios[i], offset", "((void *)0), offset",
        "is not as it was known"},
       {"(char *)req->args - __builtin", "(char *)req->args + 8 - __builtin",
        kPart}});
}

TEST(CopyWholeTest, TheStatesPageIsUsedAsItSays) {
  constexpr std::string_view kNotes = "does not note what it used";
  constexpr std::string_view kWhere = "it copies where the state does not say";
  constexpr std::string_view kMore = "that may be more than are left";
  constexpr std::string_view kStores = "what does not follow from what was";
  constexpr std::string_view kCalls = "it calls look, which may change";
  ExpectRefused(
      "fuse_copy_one",
      {{"  cs->len -= ncpy;\n", "", kNotes},
       // Worked out, and not stored.
       {"  cs->offset += ncpy;\n", "  (void)(cs->offset + ncpy);\n", kNotes},
       {"  cs->len -= ncpy;\n", "  if (cs->len - ncpy == 0) ask();\n", kNotes},
       {"  cs->offset += ncpy;\n",
        "  cs->offset += ncpy;\n  if (!*size) cs->offset += 8;\n", kStores},
       {"  cs->offset += ncpy;\n", "  cs->offset += ncpy;\n  cs->len = 8;\n",
        kStores},
       {"  cs->offset += ncpy;\n",
        "  cs->offset += ncpy;\n  *(char *)&cs->len = 0;\n", kStores},
       {"  cs->offset += ncpy;\n",
        "  cs->offset += ncpy;\n  cs->pg = (void *)*val;\n", kStores},
       {"  cs->offset += ncpy;\n", "", kNotes},
       {"  cs->offset += ncpy;\n", "  cs->offset -= ncpy;\n", kStores},
       {"pgaddr + cs->offset", "pgaddr", kWhere},
       {"kmap_local_page(cs->pg)", "kmap_local_page(cs->pg + 1)", kWhere},
       // One that may be more than the page has room for.
       {"y = cs->len;\n                     x < y ? x : y;",
        "y = cs->len;\n                     x;", kMore},
       {"  cs->offset += ncpy;\n", "  look(cs);\n", kCalls},
       {"  cs->offset += ncpy;\n", "  look(&cs->len);\n", kCalls},
       {"  cs->offset += ncpy;\n", "  set_bit(1, (void *)&cs->offset);\n",
        "it calls set_bit, which may change"},
       // The state may have another page.
       {"    if (cs->write)\n", "    fuse_copy_fill(cs);\n    if (cs->write)\n",
        kWhere},
       {"  if (val) {\n", "  if (fuse_copy_fill(cs)) return 0;\n  if (val) {\n",
        kMore}});
}

TEST(CopyWholeTest, ThePipeIsGivenWhatIsLeft) {
  constexpr std::string_view kPipe = "it gives the pipe what is not all";
  constexpr std::string_view kGiven = "the buffer that the pipe was given";
  constexpr std::string_view kCount = "it does not count the buffer";
  constexpr std::string_view kCalls = "it calls look, which may change";
  ExpectRefused(
      "fuse_copy_folio",
      {{"buf->offset = offset;", "buf->offset = 0;", kPipe},
       {"buf->len = count;", "buf->len = 8;", kPipe},
       {"  buf->page = &folio->page;\n", "", kPipe},
       {"  buf->page = &folio->page;\n",
        "  buf->page = &folio->page;\n  *(unsigned *)&buf->page = 0;\n", kPipe},
       {"  buf->offset = offset;\n", "  buf->offset = offset;\n  look(buf);\n",
        kCalls},
       {"  cs->len = 0;\n", "  buf->len--;\n", kGiven},
       {"  cs->len = 0;\n", "  look(buf);\n  cs->len = 0;\n", kCalls},
       {"  cs->len = 0;\n", "  look(cs->pipebufs - 1);\n  cs->len = 0;\n",
        kCalls},
       {"  cs->len = 0;\n", "  look(cs);\n  cs->len = 0;\n", kCalls},
       {"  cs->len = 0;\n", "  put_page((void *)cs);\n  cs->len = 0;\n",
        "it calls put_page, which may change"},
       // The state has no page then, and so no room.
       {"  cs->len = 0;\n", "", "does not note what it used"},
       {"  cs->pipebufs++;\n", "  buf->offset = 0;\n  cs->pipebufs++;\n",
        kGiven},
       {"  cs->pipebufs++;\n",
        "  buf->page = ((void *)0);\n  cs->pipebufs++;\n", kGiven},
       {"buf->len = count;", "((char *)buf)[ask()] = 1; buf->len = count;",
        "it stores in what may be the bytes"},
       {"  buf = cs->pipebufs;\n",
        "  struct pipe_buffer mine;\n  buf = &mine;\n", kCount},
       {"  buf = cs->pipebufs;\n", "  buf = cs->pipebufs + 1;\n", kPipe},
       {"  cs->nr_segs++;\n", "", kCount},
       {"  cs->pipebufs++;\n", "", kCount},
       {"  cs->nr_segs++;\n", "  cs->nr_segs++;\n  cs->nr_segs++;\n",
        "the state's nr_segs"},
       {"  cs->nr_segs++;\n", "  cs->nr_segs += 2;\n", "the state's nr_segs"},
       {"  cs->pipebufs++;\n", "  cs->pipebufs += 2;\n",
        "the state's pipebufs"},
       {"  cs->pipebufs++;\n", "  cs->pipebufs++;\n  cs->pipebufs++;\n",
        "the state's pipebufs"}});
}

// What was copied is not changed after.
TEST(CopyWholeTest, TheBytesStayAsTheyWereCopied) {
  constexpr std::string_view kStores = "it stores in what may be the bytes";
  constexpr std::string_view kGives = "which may change what it is given";
  ExpectRefused(
      "fuse_copy_one",
      {{"    __kunmap_local(pgaddr);\n",
        "    *(char *)*val = 0;\n    __kunmap_local(pgaddr);\n", kStores},
       {"    __kunmap_local(pgaddr);\n",
        "    *(char *)buf = 0;\n    __kunmap_local(pgaddr);\n", kStores},
       {"    __kunmap_local(pgaddr);\n",
        "    ((char *)pgaddr)[ask()] = 0;\n    __kunmap_local(pgaddr);\n",
        kStores},
       {"    __kunmap_local(pgaddr);\n",
        "    *(char *)8 = 0;\n    __kunmap_local(pgaddr);\n",
        "it stores where that is not known"},
       {"    __kunmap_local(pgaddr);\n", "    look(buf);\n", kGives},
       {"    __kunmap_local(pgaddr);\n", "    look(*val);\n", kGives},
       {"    __kunmap_local(pgaddr);\n", "    look(val);\n", kGives},
       {"    __kunmap_local(pgaddr);\n", "    look(cs->pg);\n", kGives},
       // By an address that is made of theirs.
       {"    __kunmap_local(pgaddr);\n", "    look(_compound_head(cs->pg));\n",
        kGives},
       {"    __kunmap_local(pgaddr);\n",
        "    look((void *)((unsigned long)*val & ~4095UL));\n", kGives},
       {"    __kunmap_local(pgaddr);\n", "    set_bit(1, *val);\n", kGives},
       {"    __kunmap_local(pgaddr);\n",
        "    static void *kept; kept = *val; look(kept);\n",
        "it stores where others find it"},
       {"    __kunmap_local(pgaddr);\n",
        "    extern void *kept; kept = *val; ask();\n",
        "it stores where others find it"},
       {"    __kunmap_local(pgaddr);\n", "    __asm__(\"\" : : \"r\"(*val));\n",
        "it has assembly"},
       {"    __kunmap_local(pgaddr);\n",
        "    __attribute__((cleanup(look))) int held = 0;\n",
        "it has a cleanup"},
       {"    fuse_copy_do(cs, &val, &size);\n  }\n  return 0;",
        "    fuse_copy_do(cs, &val, &size);\n  }\n"
        "  *(char *)val = 0;\n  return 0;",
        kStores}});
  ExpectRefused(
      "fuse_copy_folio",
      {{"  if (folio && !cs->write) flush_dcache_folio(folio);\n",
        "  folio_zero_range(folio, 0, 4096);\n", kGives},
       {"  if (folio && !cs->write) flush_dcache_folio(folio);\n",
        "  if (!cs->write) folio_zero_range(folio, 0, 4096);\n", kGives},
       {"  if (folio && !cs->write) flush_dcache_folio(folio);\n",
        "  look(kmap_local_folio(folio, 0));\n", kGives},
       {"  if (folio && !cs->write) flush_dcache_folio(folio);\n",
        "  folio_zero_range((void *)_compound_head(&folio->page), 0, 4096);\n",
        kGives},
       {"  if (folio && !cs->write) flush_dcache_folio(folio);\n",
        "  *foliop = ((void *)0);\n", kStores}});
  // The page that was copied, or, for the daemon, one that is yet to be.
  ExpectRefused(
      "fuse_copy_folios",
      {{"    nbytes -= count;\n",
        "    nbytes -= count;\n    folio_zero_range(folio, 0, 4096);\n",
        kGives},
       {"    if (folio && zeroing && count < length)",
        "    if (folio && count < length)", kGives}});
}

// Who calls these takes that for granted (read_request.h).
TEST(CopyWholeTest, TheRequestStaysAndAFailureIsBelow0) {
  constexpr std::string_view kNoError = "it may return what is no error";
  ExpectRefused(
      "fuse_copy_one",
      {{"  while (size) {", "  cs->req = ((void *)0);\n  while (size) {",
        "it stores in the state's req"},
       {"  while (size) {", "  if (ask()) return 1;\n  while (size) {",
        kNoError},
       {"  while (size) {",
        "  int n = ask();\n  if (n) return n;\n  while (size) {", kNoError}});
  ExpectRefused("fuse_copy_folio", {{"err = -2;", "err = 2;", kNoError}});
  ExpectRefused("fuse_copy_folios",
                {{"    if (err) return err;\n    nbytes",
                  "    if (err) return 1;\n    nbytes", kNoError}});
}

TEST(CopyWholeTest, WhatSaysWhatToCopyStays) {
  constexpr std::string_view kSays = "it stores in what says what to copy";
  ExpectRefused(
      "fuse_copy_folios",
      {{"    nbytes -= count;\n",
        "    nbytes -= count;\n    ap->num_folios = 1;\n", kSays},
       {"    nbytes -= count;\n",
        "    nbytes -= count;\n    ap->descs[i].offset = 1;\n", kSays}});
  ExpectRefused(
      "fuse_copy_one",
      {{"  *size -= ncpy;\n", "  *size -= ncpy;\n  cs->write = 0;\n", kSays},
       {"  *size -= ncpy;\n", "  *size -= ncpy;\n  look(size);\n", ""}});
  ExpectRefused("fuse_copy_folio", {{"!cs->skip_folio_copy && count", "count",
                                     "where it is told to skip them"}});
}

TEST(CopyWholeTest, WhatIsBesideTheCopyDoesNotMatter) {
  for (std::string_view beside :
       {"  if (__builtin_expect(!cs->iter, 0)) return -5;\n",
        "  static int seen; seen = 1;\n", "  look(0);\n",
        "  { int two[2] = {1, 2}; two[ask()] = 3; }\n"}) {
    EXPECT_THAT(Found(With(kCopies, "  while (size) {",
                           absl::StrCat(beside, "  while (size) {")))
                    .rows,
                Contains(kOneRow))
        << beside;
  }
}

// Each architecture's bitops.h names what asks a bit in its own way.
// No proof: the input is the kernel's C code. None tried.
TEST(CopyWholeTest, ABitMayBeAskedByAnotherName) {
  for (std::string_view name :
       {"test_bit", "const_test_bit", "generic_test_bit", "arch_test_bit",
        "generic_test_bit_acquire"}) {
    std::vector<std::pair<std::string_view, std::string>> renamed = {
        {"_test_bit(", absl::StrCat(name, "(")}};
    EXPECT_THAT(Found(absl::StrReplaceAll(kCopies, renamed),
                      absl::StrReplaceAll(kTypes, renamed))
                    .rows,
                Not(Contains(HasSubstr("not derived"))))
        << name;
  }
}

TEST(CopyWholeTest, WhatIsNotFollowedIsRefused) {
  ExpectRefused(
      "fuse_copy_one",
      {{"  while (size) {",
        "  if (ask()) return fuse_copy_one(cs, val, size);\n  while (size) {",
        "which calls it"},
       {"  *size -= ncpy;\n",
        "  *size -= ncpy;\n  __asm__(\"\" : : \"r\"(size));\n", ""}});
  // The place of a page's bytes, read as something else.
  ExpectRefused("fuse_copy_folios",
                {{"ap->descs[i].offset", "*((unsigned *)ap->descs + 2 * i + 1)",
                  "it does not copy each page's part"},
                 {"ap->descs[i].offset",
                  "((struct fuse_folio_desc *)((char *)&ap->descs[i] + 4))"
                  "->offset",
                  "it does not copy each page's part"}});
}

TEST(CopyWholeTest, ACopyOfSomethingElseIsRefused) {
  std::string more = absl::StrCat(
      "static void more(struct fuse_copy_state *cs) {"
      "  memcpy(cs->iter, cs->pg, 8); }"
      "static void leads(struct fuse_copy_state *cs) { more(cs); more(cs); }",
      With(kCopies, "    fuse_copy_do(cs, &val, &size);\n",
           "    fuse_copy_do(cs, &val, &size);\n    leads(cs);\n"));
  EXPECT_THAT(
      Found(more).rows,
      Contains(HasSubstr("more: it copies what is not the next that is left")));
}

TEST(CopyWholeTest, AFunctionThatIsNotAsItWasKnownIsRefused) {
  constexpr std::string_view kKnown =
      "its parameters are not as they were known";
  EXPECT_THAT(Found("int fuse_copy_one(void *cs) { return 0; }").rows,
              ElementsAre(HasSubstr(kKnown)));
  EXPECT_THAT(
      Found("int fuse_copy_one(void *cs, int val, unsigned n) { return 0; }")
          .rows,
      ElementsAre(HasSubstr(kKnown)));
  EXPECT_THAT(
      Found("int fuse_copy_one(void *cs, void *val, int n) { return 0; }").rows,
      ElementsAre(HasSubstr(kKnown)));
  EXPECT_THAT(Found("int fuse_copy_one(void *cs, void *val, unsigned n) "
                    "{ return -5; }")
                  .rows,
              ElementsAre(HasSubstr("it copies nothing")));
}

// What is given to fuse_copy_folio is the state that it has, and what does not
// write is asked where the state leaves the pages out too.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(CopyWholeTest, AnotherStateIsRefused) {
  ExpectRefused(
      "fuse_copy_folios",
      {{"    err = fuse_copy_folio(cs, &ap->folios[i], offset, count);",
        "    struct fuse_copy_state dummy = {0};\n"
        "    err = fuse_copy_folio(&dummy, &ap->folios[i], offset, count);",
        "it copies to another state than its own"}});
  ExpectRefused("fuse_copy_folio",
                {{"  while (!cs->skip_folio_copy && count) {",
                  "  if (!cs->write && cs->skip_folio_copy) return 42;\n"
                  "  while (!cs->skip_folio_copy && count) {",
                  ""}});
}

}  // namespace
}  // namespace dcfs

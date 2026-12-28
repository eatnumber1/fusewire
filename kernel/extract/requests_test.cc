// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The analysis (analysis.h) on conversions of a request's address, or of the
// address of what points to one, to another type (O3 of the design note): what
// the kernel does with such an address that cannot set the request's args, and
// the near misses that must still refuse.
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis_fixture.h"

namespace dcfs {
namespace {

using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;
using ::testing::UnorderedElementsAreArray;

// include/linux/err.h (v7.3), its macros expanded; dev_uring.c's entry of the
// ring, which holds a request; and what the functions below are given.
constexpr std::string_view kRequests = R"(
extern struct fuse_args global_args;
struct fuse_ring_ent { int n; struct fuse_req *fuse_req; };
struct shadow { struct fuse_args *a; };
static inline bool IS_ERR(const void *ptr) {
  return __builtin_expect(
      !!((unsigned long)(void *)((unsigned long)ptr) >= (unsigned long)-4095),
      0);
}
static inline long PTR_ERR(const void *ptr) { return (long)ptr; }
struct fuse_req *get_req(void);
void kfree(const void *);
struct kmem_cache;
void kmem_cache_free(struct kmem_cache *s, void *p);
void *memcpy(void *, const void *, unsigned long);
extern const void *kept;
)";

std::vector<std::string> RequestRows(std::string_view code) {
  return RowsOf(absl::StrCat(kRequests, code));
}

std::string Converts(std::string_view text, std::string_view to) {
  return absl::StrCat("`", text, "` converts a struct fuse_req's address to `",
                      to, "`");
}
std::string ConvertsHolder(std::string_view text, std::string_view to) {
  return absl::StrCat(
      "`", text,
      "` converts the address of a pointer to a struct fuse_req to `", to, "`");
}

// dev.c's __fuse_simple_request: IS_ERR compares the address, and where it says
// that the pointer is an error, there is no request for PTR_ERR to have.
TEST(RequestsTest, AnErrorIsNoRequestsAddress) {
  EXPECT_THAT(RequestRows(R"(
long funnel(void) {
  struct fuse_req *req;
  req = get_req();
  if (IS_ERR(req))
    return PTR_ERR(req);
  return 0;
}
long in_a_block(int *err) {
  struct fuse_req *req = get_req();
  if (IS_ERR(req)) {
    *err = PTR_ERR(req);
    return 1;
  }
  return 0;
}
static bool is_none(const void *ptr) { return !ptr || IS_ERR(ptr) == 1; }
static bool same(const void *a, const void *b) { return a == b; }
bool compared(struct fuse_req *req) { return same(req, kept); }
)"),
              IsEmpty());
}

// No proof: the input is the kernel's C code. None tried.
TEST(RequestsTest, AnErrorIsTheSameWhereAPointerHas32Bits) {
  std::string code = absl::StrCat(kPrelude, kRequests, R"(
long funnel(void) {
  struct fuse_req *req = get_req();
  if (IS_ERR(req)) return PTR_ERR(req);
  return 0;
})");
  EXPECT_THAT(RowsOfUnits({{.name = "fs/fuse/fixture.c", .code = code}},
                          {"-std=gnu11", "--target=mips-linux-gnu"}, "",
                          KernelStages()),
              absl_testing::IsOkAndHolds(IsEmpty()));
}

TEST(RequestsTest, AConversionWhereItMayBeARequestIsARow) {
  std::vector<std::string> rows;
  std::string code = R"(
static long stored(const void *ptr) { kept = ptr; return 0; }
static bool changed(const void *ptr) { *(long *)ptr = 0; return !ptr; }
static bool IS_ERR_or_not(const void *ptr) {
  return (unsigned long)ptr <= (unsigned long)-4095;
}
static bool is_large(const void *ptr) {
  return (unsigned long)ptr >= (unsigned long)-409500;
}
static bool is_signed(const void *ptr) { return (long)ptr >= (long)-4095; }
static bool of_another(const void *ptr) {
  return (unsigned long)kept >= (unsigned long)-4095;
}
bool declared(const void *ptr);
)";
  auto add = [&](std::string_view function, std::string_view body) {
    absl::StrAppend(&code, "long ", function,
                    "(struct fuse_req *other, int n) {\n"
                    "  struct fuse_req *req = get_req();\n  ",
                    body, "\n  return 0;\n}\n");
    rows.push_back(Refused(function, Converts("req", "const void *")));
  };
  add("untested", "return PTR_ERR(req);");
  add("after_it", "if (IS_ERR(req)) n = 1; return PTR_ERR(req);");
  add("in_the_else", "if (IS_ERR(req)) n = 1; else return PTR_ERR(req);");
  add("negated", "if (!IS_ERR(req)) return PTR_ERR(req);");
  add("or_not", "if (IS_ERR(req) || n) return PTR_ERR(req);");
  add("another", "if (IS_ERR(other)) return PTR_ERR(req);");
  add("given_again",
      "if (IS_ERR(req)) { req = get_req(); return PTR_ERR(req); }");
  add("jumped_to",
      "if (n) goto in; if (IS_ERR(req)) { in: return PTR_ERR(req); }");
  add("switched_to",
      "switch (n) { default: if (IS_ERR(req)) { case 1: return PTR_ERR(req); "
      "} }");
  add("by_its_address",
      "struct fuse_req **p = &req; "
      "if (IS_ERR(req)) { *p = other; return PTR_ERR(req); }");
  add("the_other_way", "if (IS_ERR_or_not(req)) return PTR_ERR(req);");
  add("too_large", "if (is_large(req)) return PTR_ERR(req);");
  add("as_signed", "if (is_signed(req)) return PTR_ERR(req);");
  add("not_of_it", "if (of_another(req)) return PTR_ERR(req);");
  add("stored_by_it", "return stored(req);");
  add("changed_by_it", "return changed(req);");
  add("only_declared", "return declared(req);");
  add("by_a_pointer", "bool (*test)(const void *) = IS_ERR; return test(req);");
  add("stored_here", "kept = req;");
  EXPECT_THAT(RequestRows(code), UnorderedElementsAreArray(rows));
}

// fuse_request_free (dev.c) and dev_uring.c's frees of an entry: memory given
// back is none of the request's any more.
TEST(RequestsTest, AFreedAddressIsNoRequests) {
  EXPECT_THAT(RequestRows(R"(
static struct kmem_cache *cache;
void request(struct fuse_req *req) { kmem_cache_free(cache, req); }
void entry(struct fuse_ring_ent *ent) { kfree(ent); }
void of_the_cache(struct fuse_req *req) { kmem_cache_free((void *)req, 0); }
)"),
              UnorderedElementsAre(
                  Refused("of_the_cache", Converts("(void *)req", "void *"))));
}

// fuse_copy_init (dev.c): a pointer that is cleared is NULL.
TEST(RequestsTest, AClearedPointerIsNull) {
  std::string holder = ConvertsHolder("ent", "void *");
  EXPECT_THAT(RequestRows(R"(
void cleared(struct fuse_ring_ent *ent) { memset(ent, 0, sizeof(*ent)); }
void in_part(struct fuse_ring_ent *ent) { memset(ent, 0, 4); }
void request(struct fuse_req *req) { memset(req, 0, sizeof(*req)); }
void to_ones(struct fuse_ring_ent *ent) { memset(ent, 1, sizeof(*ent)); }
void past_it(struct fuse_ring_ent *ent) { memset(ent, 0, 2 * sizeof(*ent)); }
void unknown(struct fuse_ring_ent *ent, int n) { memset(ent, 0, n); }
void *returned(struct fuse_ring_ent *ent) {
  return memset(ent, 0, sizeof(*ent));
}
)"),
              UnorderedElementsAre(
                  Refused("to_ones", holder), Refused("past_it", holder),
                  Refused("unknown", holder), Refused("returned", holder)));
}

// dev_uring.c's fuse_uring_add_to_pq and the function that takes the entry out
// again: a request's own field that every load converts back.
TEST(RequestsTest, AnEntryARequestKeepsIsTakenOutAsWhatItIs) {
  constexpr std::string_view kKeeps = R"(
void put(struct fuse_ring_ent *ent, struct fuse_req *req) {
  req->ring_entry = ent;
}
int take(struct fuse_req *req) {
  struct fuse_ring_ent *ent;
  ent = req->ring_entry;
  if (!req->ring_entry)
    return 0;
  req->ring_entry = 0;
  return ent->n;
})";
  EXPECT_THAT(RequestRows(kKeeps), IsEmpty());
  std::string row = Refused("put", ConvertsHolder("ent", "void *"));
  for (std::string_view other :
       {"void as_another(struct fuse_req *req) {\n"
        "  struct shadow *s = req->ring_entry;\n"
        "  s->a = &global_args;\n}",
        "void untyped(struct fuse_req *req) { kept = req->ring_entry; }",
        "void by_its_address(struct fuse_req *req) {\n"
        "  void **p = &req->ring_entry;\n}",
        "struct fuse_req *other(void);\n"
        "struct shadow *by_a_cast(void) {\n"
        "  return (struct shadow *)other()->ring_entry;\n}",
        // Taken out as what it is not.
        "void another_in(struct fuse_req *req, struct shadow *s) {\n"
        "  req->ring_entry = s;\n}",
        "void untyped_in(struct fuse_req *req, void *p) {\n"
        "  req->ring_entry = p;\n}",
        "void moved(struct fuse_req *req) { req->ring_entry += 8; }"}) {
    EXPECT_THAT(RequestRows(absl::StrCat(kKeeps, other)),
                UnorderedElementsAre(row))
        << other;
  }
  // The value of the store has no type to go by.
  EXPECT_THAT(RequestRows(absl::StrCat(kKeeps, R"(
void kept_too(struct fuse_ring_ent *ent, struct fuse_req *req) {
  kept = req->ring_entry = ent;
}
void in_another(struct fuse_ring_ent *ent, void **to) { *to = ent; })")),
              UnorderedElementsAre(
                  Refused("kept_too", ConvertsHolder("ent", "void *")),
                  Refused("in_another", ConvertsHolder("ent", "void *"))));
}

// include/trace/bpf_probe.h (v7.3): a tracepoint gives a BPF program the
// address as a number.
TEST(RequestsTest, ANumberForABpfProgramSetsNoArgs) {
  auto traced = [](std::string_view function, std::string_view given,
                   std::string_view after = "") {
    return absl::StrCat("void ", function,
                        "(void *data, const struct fuse_req *req) {\n  ", given,
                        "(data, ({ __typeof__(req) src = (req); u64 dst; "
                        "memcpy(&dst, &src, sizeof(dst)); ",
                        after, "(u64)dst; }));\n}\n");
  };
  std::string code =
      "extern u64 number;\n"
      "void bpf_trace_run1(void *prog, u64 arg1);\n"
      "void other_run1(void *prog, u64 arg1);\n";
  absl::StrAppend(
      &code, traced("probe", "bpf_trace_run1"), traced("not_bpf", "other_run1"),
      traced("elsewhere_too", "bpf_trace_run1", "number = dst; "),
      traced("by_its_address", "bpf_trace_run1", "u64 *p = &dst; "));
  std::string row = ConvertsHolder("&src", "const void *");
  EXPECT_THAT(RequestRows(code),
              UnorderedElementsAre(Refused("not_bpf", row),
                                   Refused("elsewhere_too", row),
                                   Refused("by_its_address", row)));
}

}  // namespace
}  // namespace dcfs

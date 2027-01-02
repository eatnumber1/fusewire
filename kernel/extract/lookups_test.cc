// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Which nodes in replies the kernel counts as looked up (lookups.h), of a small
// dir.c with the shapes of the kernels' own, and of one change of it at a time.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/lookups.h"

#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"
#include "kernel/extract/opcodes.h"

namespace dcfs {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

constexpr std::string_view kTypes = R"(
typedef unsigned u32;
typedef unsigned long size_t;
typedef unsigned long long u64;
int ask(void);
void look(void *p);
void put(const void *p);
void *memset(void *p, int c, size_t n);
void *memchr(const void *p, int c, size_t n);
_Bool IS_ERR(const void *p);
long PTR_ERR(const void *p);
void *ERR_PTR(long error);
struct inode { int number; struct file *file; };
struct dentry { struct inode *inode; };
struct dentry *d_alloc(struct dentry *parent);
struct dentry *d_splice_alias(struct inode *inode, struct dentry *entry);
struct inode *iget5_locked(int sb, u32 hash, int (*same)(void), int (*set)(void),
                           void *data);
struct inode *new_inode(int sb);
struct fuse_attr { u64 ino; u64 size; u32 mode; u32 flags; };
struct fuse_entry_out { u64 nodeid; u64 generation; struct fuse_attr attr; };
struct fuse_dirent { u64 ino; u32 namelen; char name[]; };
struct fuse_direntplus {
  struct fuse_entry_out entry_out; struct fuse_dirent dirent;
};
struct fuse_forget_in { u64 nlookup; };
struct fuse_forget_one { u64 nodeid; u64 nlookup; };
struct fuse_forget_link { struct fuse_forget_one forget_one; };
struct fuse_in_arg { unsigned size; const void *value; };
struct fuse_arg { unsigned size; void *value; };
struct fuse_args {
  u64 nodeid; u32 opcode; _Bool out_argvar:1;
  struct fuse_in_arg in_args[4]; struct fuse_arg out_args[2];
};
struct fuse_conn { unsigned submounts:1; unsigned local:1; };
struct fuse_inode {
  struct inode inode; u64 nodeid; u64 nlookup; struct fuse_conn *fc;
  struct fuse_forget_link *forget;
};
struct name {
  union { struct { u32 len, hash; }; u64 hash_len; }; const char *name;
};
struct super_operations {
  struct inode *(*alloc_inode)(int sb); void (*evict_inode)(struct inode *inode);
};
struct inode_operations { int (*lookup)(struct dentry *entry); };
long fuse_simple_request(struct fuse_args *args);
)";

constexpr std::string_view kCommon = R"(
static struct fuse_inode *get_fuse_inode(struct inode *inode) {
  return (struct fuse_inode *)((char *)inode -
                               __builtin_offsetof(struct fuse_inode, inode));
}
static u64 get_node_id(struct inode *inode) {
  return get_fuse_inode(inode)->nodeid;
}
static int invalid_nodeid(u64 nodeid) { return !nodeid || nodeid == 1; }
static int fuse_invalid_attr(struct fuse_attr *attr) {
  return attr->size > 1000 || (attr->mode & 7) > 4;
}
static void fuse_queue_forget(struct fuse_forget_link *forget, u64 nodeid,
                              u64 nlookup) {
  forget->forget_one.nodeid = nodeid;
  forget->forget_one.nlookup = nlookup;
  look(forget);
}
static struct inode *fuse_iget(struct fuse_conn *fc, u64 nodeid,
                               struct fuse_attr *attr) {
  struct inode *inode;
  struct fuse_inode *fi;
  if (fc->submounts && attr->flags) return new_inode(0);
retry:
  inode = iget5_locked(0, nodeid, ask, ask, &nodeid);
  if (!inode) return 0;
  if (ask()) {
    put(inode);
    goto retry;
  }
  fi = get_fuse_inode(inode);
  look(&fi->nodeid);
  fi->nlookup++;
  return inode;
}
static void fuse_lookup_init(struct fuse_args *args, u64 nodeid,
                             struct fuse_entry_out *outarg) {
  args->opcode = 1;
  args->nodeid = nodeid;
  args->out_args[0].size = sizeof(struct fuse_entry_out);
  args->out_args[0].value = outarg;
}
)";

constexpr std::string_view kLookup = R"(
static int fuse_lookup_name(struct fuse_conn *fc, u64 dir,
                            struct fuse_forget_link *forget,
                            struct fuse_entry_out *outarg, struct inode **inode) {
  struct fuse_args args = {};
  int err;
  fuse_lookup_init(&args, dir, outarg);
  err = fuse_simple_request(&args);
  if (err || !outarg->nodeid) goto out;
  err = -5;
  if (fuse_invalid_attr(&outarg->attr)) goto out;
  if (outarg->nodeid == 1 && outarg->generation != 0) outarg->generation = 0;
  *inode = fuse_iget(fc, outarg->nodeid, &outarg->attr);
  err = -12;
  if (!*inode) {
    fuse_queue_forget(forget, outarg->nodeid, 1);
    goto out;
  }
  err = 0;
out:
  put(forget);
  return err;
}
)";

constexpr std::string_view kRevalidate = R"(
static int fuse_dentry_revalidate(struct inode *inode, struct inode *dir,
                                  struct fuse_forget_link *forget) {
  struct fuse_args args = {};
  struct fuse_entry_out outarg;
  int ret;
  fuse_lookup_init(&args, get_node_id(dir), &outarg);
  ret = fuse_simple_request(&args);
  if (!ret && !outarg.nodeid) ret = -2;
  if (!ret) {
    if (outarg.nodeid != get_node_id(inode) || ask()) {
      fuse_queue_forget(forget, outarg.nodeid, 1);
      return 0;
    }
    get_fuse_inode(inode)->nlookup++;
  }
  put(forget);
  if (ret || fuse_invalid_attr(&outarg.attr)) return 0;
  return 1;
}
)";

constexpr std::string_view kCreate = R"(
static int create_new_entry(struct fuse_args *args, struct fuse_conn *fc,
                            struct dentry *entry, u32 mode,
                            struct fuse_forget_link *forget) {
  struct fuse_entry_out outarg;
  struct inode *inode;
  long err;
  memset(&outarg, 0, sizeof(outarg));
  args->out_args[0].value = &outarg;
  look(args);
  err = fuse_simple_request(args);
  if (err < 0) goto out;
  err = -5;
  if (invalid_nodeid(outarg.nodeid) || fuse_invalid_attr(&outarg.attr)) goto out;
  if ((outarg.attr.mode ^ mode) & 0xf000) goto out;
  inode = fuse_iget(fc, outarg.nodeid, &outarg.attr);
  if (!inode) {
    fuse_queue_forget(forget, outarg.nodeid, 1);
    return -12;
  }
  entry = d_splice_alias(inode, entry);
  if (IS_ERR(entry)) return PTR_ERR(entry);
  return 0;
out:
  put(forget);
  return err;
}
)";

constexpr std::string_view kStream = R"(
static int fuse_direntplus_link(struct fuse_conn *fc, struct dentry *parent,
                                struct fuse_direntplus *direntplus) {
  struct fuse_entry_out *o = &direntplus->entry_out;
  struct fuse_dirent *dirent = &direntplus->dirent;
  struct name name = {{{.len = dirent->namelen}}, .name = dirent->name};
  struct dentry *dentry;
  struct dentry *alias;
  struct inode *inode;
  if (!o->nodeid) return 0;
  if (name.name[0] == '.' && name.len == 1) return 0;
  if (invalid_nodeid(o->nodeid)) return -5;
retry:
  dentry = d_alloc(parent);
  if (IS_ERR(dentry)) return PTR_ERR(dentry);
  if (ask()) {
    inode = dentry->inode;
    if (inode && get_node_id(inode) != o->nodeid) inode = 0;
    if (!inode) {
      put(dentry);
      goto retry;
    }
    get_fuse_inode(inode)->nlookup++;
  } else {
    inode = fuse_iget(fc, o->nodeid, &o->attr);
    if (!inode) inode = ERR_PTR(-12);
    alias = d_splice_alias(inode, dentry);
    if (alias) {
      put(dentry);
      dentry = alias;
    }
    if (IS_ERR(dentry)) {
      if (!IS_ERR(inode)) get_fuse_inode(inode)->nlookup--;
      return PTR_ERR(dentry);
    }
  }
  return 0;
}
static void fuse_force_forget(u64 nodeid) {
  struct fuse_args args = {};
  struct fuse_forget_in inarg;
  memset(&inarg, 0, sizeof(inarg));
  inarg.nlookup = 1;
  args.opcode = 2;
  args.nodeid = nodeid;
  args.in_args[0].value = &inarg;
  fuse_simple_request(&args);
}
static int parse_dirplusfile(char *buf, size_t nbytes, struct fuse_conn *fc,
                             struct dentry *parent) {
  while (nbytes >= sizeof(struct fuse_direntplus)) {
    struct fuse_direntplus *direntplus = (struct fuse_direntplus *)buf;
    struct fuse_dirent *dirent = &direntplus->dirent;
    size_t reclen = (sizeof(*direntplus) + direntplus->dirent.namelen + 7) & ~7;
    int ret;
    if (!dirent->namelen) return -5;
    if (reclen > nbytes) break;
    if (memchr(dirent->name, '/', dirent->namelen) != 0) return -5;
    buf += reclen;
    nbytes -= reclen;
    ret = fuse_direntplus_link(fc, parent, direntplus);
    if (ret) fuse_force_forget(direntplus->entry_out.nodeid);
  }
  return 0;
}
)";

constexpr std::string_view kOthers = R"(
struct inode *fuse_alloc_inode(int sb) {
  struct fuse_inode *fi = (struct fuse_inode *)new_inode(sb);
  fi->nlookup = 0;
  return &fi->inode;
}
void fuse_evict_inode(struct inode *inode) {
  struct fuse_inode *fi = get_fuse_inode(inode);
  if (fi->nlookup) fuse_queue_forget(fi->forget, fi->nodeid, fi->nlookup);
}
struct inode *fuse_get_root_inode(struct fuse_conn *fc) {
  struct fuse_attr attr;
  struct inode *inode;
  memset(&attr, 0, sizeof(attr));
  inode = fuse_iget(fc, 1, &attr);
  if (inode) get_fuse_inode(inode)->nlookup--;
  return inode;
}
static const struct super_operations fuse_super_operations = {
  .alloc_inode = fuse_alloc_inode, .evict_inode = fuse_evict_inode,
};
)";

std::vector<std::string> RowsOf(std::string_view code) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> unit =
      ParseUnit(absl::StrCat(kTypes, "# 1 \"fs/fuse/dir.c\"\n", kCommon, code),
                {"-std=gnu11"}, "fs/fuse/dir.c");
  if (!unit.ok()) {
    return {unit.status().ToString()};
  }
  std::vector<clang::ASTContext *> contexts = {&(*unit)->getASTContext()};
  std::vector<std::string> requests = {
      "k fs/fuse/dir.c:fuse_lookup_name#1 derived | via=fuse_simple_request | "
      "op=1[FUSE_LOOKUP] | in=-",
      "k fs/fuse/dir.c:fuse_queue_forget not derived"};
  std::vector<Opcode> opcodes = {{.name = "FUSE_LOOKUP", .value = 1},
                                 {.name = "FUSE_FORGET", .value = 2}};
  std::vector<std::string> rows =
      LookupRows("k", contexts, "", requests, opcodes);
  // Each kernel has functions that run it.
  std::erase_if(rows, [](std::string_view row) {
    return absl::StrContains(row, "fuse_iget not derived");
  });
  return rows;
}

// The rows of `code` with `to` for `from`, or what is wrong with that.
std::vector<std::string> RowsWith(std::string_view code, std::string_view from,
                                  std::string_view to) {
  std::string changed = absl::StrReplaceAll(code, {{from, to}});
  return changed == code
             ? std::vector{absl::StrCat("nothing is changed: ", from)}
             : RowsOf(changed);
}

std::string Row(std::string_view rest) {
  return absl::StrCat("k lookup fs/fuse/dir.c:", rest);
}

TEST(LookupsTest, AnEntryIsCountedButForWhatItIsRefusedFor) {
  EXPECT_THAT(
      RowsOf(kLookup),
      ElementsAre(Row("fuse_lookup_name | one; none if "
                      "`fuse_invalid_attr(&outarg->attr)`; none if not "
                      "`outarg->nodeid` | forgets=queue | for=FUSE_LOOKUP")));
  EXPECT_THAT(RowsOf(kRevalidate),
              ElementsAre(HasSubstr("fuse_dentry_revalidate | one; none if not "
                                    "`outarg.nodeid` | forgets=queue")));
  EXPECT_THAT(RowsOf(kCreate),
              ElementsAre(HasSubstr(
                  "create_new_entry | one; none if "
                  "`(outarg.attr.mode ^ mode) & 0xf000`; none if "
                  "`fuse_invalid_attr(&outarg.attr)`; none if "
                  "`invalid_nodeid(outarg.nodeid)` | forgets=queue")));
}

// Of each reply of a READDIRPLUS some entries end the look at it.
TEST(LookupsTest, EachEntryOfAStreamIsCounted) {
  EXPECT_THAT(
      RowsOf(kStream),
      ElementsAre(HasSubstr(
          "parse_dirplusfile | one; none, nor of those after it, if "
          "`memchr(dirent->name, '/', dirent->namelen)`; none if `name.len == "
          "1` and `name.name[0] == '.'`; none, nor of those after it, if "
          "`reclen > nbytes`; none, nor of those after it, if not "
          "`dirent->namelen`; none if not `direntplus->entry_out.nodeid` | "
          "forgets=request")));
}

TEST(LookupsTest, WhatHasNoReplyHasRowsOfItsOwn) {
  EXPECT_THAT(
      RowsOf(kOthers),
      ElementsAre("k forget fs/fuse/dir.c:fuse_evict_inode | `fi->nodeid` | "
                  "`fi->nlookup` | after asking `fi->nlookup`",
                  Row("fuse_get_root_inode | none of `1`, which no reply "
                      "has")));
  EXPECT_THAT(RowsWith(kOthers, "->nlookup--", "->nodeid"),
              Contains(Row("fuse_get_root_inode | one of `1`, which no reply "
                           "has")));
  EXPECT_THAT(RowsWith(kOthers, "if (fi->nlookup)", ""),
              Contains(HasSubstr("| `fi->nlookup` | after asking nothing")));
  for (const auto &[from, to] :
       std::vector<std::pair<std::string, std::string>>{
           {"fi->nlookup = 0", "fi->nlookup = 1"},
           {"fi->nlookup = 0", "fi->nlookup++"},
           {".alloc_inode = fuse_alloc_inode,", ""},
           {"->nlookup--", "->nlookup++"},
           {"->nlookup--", "->nlookup = 0"}}) {
    EXPECT_THAT(RowsWith(kOthers, from, to),
                Contains(HasSubstr("not derived: which lookups it counts")))
        << to;
  }
}

// A FORGET of what no parameter names is of what this does not know.
TEST(LookupsTest, AForgetThatItsCallDoesNotSayIsRefused) {
  EXPECT_THAT(
      RowsWith(absl::StrCat("static void drop(struct fuse_inode *fi) {"
                            "  fi->forget->forget_one.nlookup = 1; }",
                            kOthers),
               "fuse_queue_forget(fi->forget, fi->nodeid, fi->nlookup)",
               "drop(fi)"),
      Contains(HasSubstr("drop not derived: which lookups it counts: it "
                         "forgets a node that no `nodeid` and `nlookup` say")));
}

// Nor does a function that a reply is read with say which node it counts, where
// another calls it that has no reply.
TEST(LookupsTest, ALookupThatItsCallDoesNotSayIsRefused) {
  EXPECT_THAT(
      RowsWith(
          absl::StrCat(
              "static void count(struct fuse_inode *fi) { fi->nlookup++; }",
              kLookup,
              "void found(struct inode *inode) {"
              "  fuse_iget(get_fuse_inode(inode)->fc, 1, 0);"
              "  count(get_fuse_inode(inode)); }"),
          "err = 0;", "err = 0; count(get_fuse_inode(*inode));"),
      Contains(HasSubstr("found not derived: which lookups it counts: it calls "
                         "count, which counts one that no `nodeid` says")));
}

// No proof: what the analysis makes of C has no model to prove against. None
// tried.
TEST(LookupsTest, TwoLookupsOfAFunctionAreRefused) {
  EXPECT_THAT(
      RowsWith(kOthers, "  memset(&attr, 0, sizeof(attr));\n",
               "  memset(&attr, 0, sizeof(attr));\n"
               "  if (attr.mode) return fuse_iget(fc, 99, &attr);\n"),
      Contains(HasSubstr("fuse_get_root_inode not derived: which lookups it "
                         "counts: it looks up more than one node: `99`, `1`")));
}

// What the kernel writes another way is the same.
TEST(LookupsTest, AnotherWayToWriteItIsTheSame) {
  for (const auto &[code, from, to] :
       std::vector<std::tuple<std::string_view, std::string, std::string>>{
           {kRevalidate, "outarg.nodeid != get_node_id(inode) || ask()",
            "!(get_node_id(inode) == outarg.nodeid)"},
           {kRevalidate, "if (!ret) {", "if (__builtin_expect(!ret, 1)) {"},
           {kLookup, "struct fuse_args args = {};",
            "struct fuse_args args = {}; args.out_argvar = 0;"},
           {kCreate, "look(args);", "args->out_argvar = 1;"},
           {kCreate, "err < 0", "!(err >= 0)"},
           {kStream, "if (!inode) inode = ERR_PTR(-12);",
            "if (!inode) return -12;"},
           {kStream, "goto retry;", "return -5;"}}) {
    EXPECT_EQ(RowsWith(code, from, to), RowsOf(code)) << to;
  }
}

// What has nothing to do with the entry changes nothing, whatever it is.
TEST(LookupsTest, OtherCodeIsRunBesideIt) {
  constexpr std::string_view kBefore = "err = fuse_simple_request(&args);";
  constexpr std::string_view kAfter = "err = -5;";
  for (std::string_view other :
       {R"(asm("" : : "r"(forget));)", "__attribute__((cleanup(look))) int n;",
        "static const int most = 3; if (most > ask()) look(0);",
        "static int calls; calls = 1;", "char b[4]; b[ask()] = 0; look(b);",
        "char b[4]; if (b[ask()]) look(0);", "fill(&args);",
        "void *p = ERR_PTR(ask()); if (IS_ERR(p)) look(p);",
        "if (IS_ERR(\"none\") || IS_ERR(0)) look(0);",
        "if (PTR_ERR(ERR_PTR(0))) look(0);",
        "fc->local = 1; if (fc->local) look(0);"}) {
    EXPECT_EQ(RowsWith(absl::StrCat("static void fill(struct fuse_args *args) {"
                                    "  if (ask()) args->nodeid = 3; }",
                                    kLookup),
                       kBefore, absl::StrCat("{ ", other, " }", kBefore)),
              RowsOf(kLookup))
        << other;
  }
  for (std::string_view other :
       {"if (outarg->nodeid == 1 && ask()) look(0);",
        "if (fuse_invalid_attr(&outarg->attr)) goto out;",
        "if (outarg->nodeid == 1 && outarg->nodeid == 1) look(0);",
        "if (outarg->nodeid != 1 && outarg->nodeid != 1) look(0);"}) {
    EXPECT_EQ(RowsWith(kLookup, kAfter, absl::StrCat(other, kAfter)),
              RowsOf(kLookup))
        << other;
  }
  EXPECT_EQ(RowsWith(kCreate, "if (err < 0) goto out;",
                     "if (err > 0) look(0); if (err < 0) goto out;"),
            RowsOf(kCreate));
}

TEST(LookupsTest, AnotherConditionIsSaid) {
  EXPECT_THAT(RowsWith(kLookup, "err = -5;",
                       "err = -5; if (outarg->attr.ino > 9) goto out;"),
              ElementsAre(HasSubstr("; none if `outarg->attr.ino > 9`;")));
  EXPECT_THAT(
      RowsWith(kLookup, "err = -5;",
               "err = -5; if (ask() && (int)outarg->attr.ino) goto out;"),
      ElementsAre(HasSubstr("not derived")));
}

// A bit of the connection that something here sets may be 1.
TEST(LookupsTest, ABitThatIsSetHereIsNotZero) {
  EXPECT_THAT(RowsOf(absl::StrCat(kLookup,
                                  "void init(struct fuse_conn *fc) {"
                                  "  *fc = (struct fuse_conn){.submounts = 1};"
                                  "}")),
              ElementsAre(HasSubstr("fuse_lookup_name not derived")));
  EXPECT_THAT(
      RowsOf(absl::StrCat(
          kLookup,
          "void init(struct fuse_conn *fc) { fc->submounts = ask(); }")),
      ElementsAre(HasSubstr(
          "fuse_lookup_name not derived: which lookups it counts: it counts no "
          "lookup of an entry, and has asked nothing of it that says so: ")));
  // A store in a pointer to one stores in none.
  std::string pointer =
      absl::StrCat(kLookup,
                   "void init(struct fuse_conn *fc, struct fuse_conn *other) {"
                   "  fc = other; look(fc); }");
  EXPECT_EQ(RowsOf(pointer), RowsOf(kLookup));
}

// What is not followed is no row that says something.
TEST(LookupsTest, WhatIsNotKnownIsRefused) {
  for (const auto &[code, from, to, why] : std::vector<
           std::tuple<std::string_view, std::string, std::string, std::string>>{
           {kLookup, "fuse_queue_forget(forget, outarg->nodeid, 1);", "",
            "it counts no lookup of an entry, and has asked nothing"},
           {kLookup, "outarg->nodeid, 1);", "outarg->nodeid, 2);",
            "it forgets another node than the entry's, or not one lookup"},
           {kLookup, "outarg->nodeid, 1);", "dir, 1);",
            "it forgets another node than the entry's"},
           {kLookup, "fuse_iget(fc, outarg->nodeid,", "fuse_iget(fc, dir,",
            "of an inode that is not known for the entry's"},
           {kLookup, "err = 0;", "get_fuse_inode(*inode)->nlookup++; err = 0;",
            "it counts one entry twice"},
           {kLookup, "err = 0;",
            "fuse_queue_forget(forget, outarg->nodeid, 1); err = 0;",
            "it counts one entry twice, or forgets one that it counted"},
           {kLookup, "err = 0;", "fuse_queue_forget(forget, dir, 1); err = 0;",
            "it forgets another node than the entry's"},
           {kLookup, "fuse_queue_forget(forget, outarg->nodeid, 1);",
            "fuse_queue_forget(forget + ask(), outarg->nodeid, 1);",
            "it forgets another node than the entry's"},
           {kLookup, "if (err || !outarg->nodeid)", "if (err) return err;",
            "it counts none"},
           {kLookup, "fuse_simple_request(&args);",
            "fuse_simple_request(&args) || fuse_simple_request(&args);",
            "it asks for a second entry"},
           {kLookup, "fuse_simple_request(&args);",
            "({ static struct fuse_args one; fuse_simple_request(&one); });",
            "it sends what is not known"},
           {kLookup, "fuse_lookup_init(&args, dir, outarg);",
            "fuse_lookup_init(&args, dir, outarg);"
            " fuse_queue_forget(forget, dir, 2);",
            "it forgets another node than the entry's"},
           {kLookup, "err = 0;",
            "fuse_lookup_name(fc, dir, forget, outarg, inode); err = 0;",
            "it calls fuse_lookup_name, which calls it"},
           {kLookup, "dir, outarg);", "dir, outarg + 1);",
            "the entry of a reply goes to what is not known"},
           {kLookup, "fuse_lookup_init(&args, dir, outarg);",
            "fuse_lookup_init(&args, dir, outarg); fuse_iget(fc, dir, 0);",
            "of an inode that is not known"},
           {kRevalidate, "get_fuse_inode(inode)->nlookup++;",
            "get_fuse_inode(dir)->nlookup++;",
            "of an inode that is not known for the entry's"},
           {kRevalidate, "get_fuse_inode(inode)->nlookup++;",
            "get_fuse_inode(inode)->nlookup--;",
            "it takes back a lookup that it did not count"},
           {kRevalidate, "get_fuse_inode(inode)->nlookup++;",
            "get_fuse_inode(inode)->nlookup += 2;",
            "of an inode that is not known"},
           {kStream, "inarg.nlookup = 1;", "inarg.nlookup = 2;",
            "it forgets another node than the entry's, or not one lookup"},
           {kStream, "args.nodeid = nodeid;", "",
            "it forgets another node than the entry's"},
           {kStream,
            "if (ret) fuse_force_forget(direntplus->entry_out.nodeid);",
            "if (ret) nbytes = direntplus->entry_out.nodeid;",
            "it counts no lookup of an entry, and has asked nothing"},
       }) {
    EXPECT_THAT(RowsWith(code, from, to),
                Contains(AllOf(HasSubstr(" not derived: which lookups it "
                                         "counts: "),
                               HasSubstr(why))))
        << to;
  }
}

// One that nothing asks for is no row.
TEST(LookupsTest, NoEntryIsNoRow) { EXPECT_THAT(RowsOf(""), IsEmpty()); }

}  // namespace
}  // namespace dcfs

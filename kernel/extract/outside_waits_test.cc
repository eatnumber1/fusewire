// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What fs/fuse may wait for in the rest of the kernel (outside_waits.h), of a
// small mm/truncate.c with the shapes of the kernels' own.
// No proof: what the analysis makes of C has no model to prove against. None
// tried.
#include "kernel/extract/outside_waits.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_set.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "clang/AST/ASTContext.h"
#include "clang/Frontend/ASTUnit.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "kernel/extract/analysis.h"

namespace dcfs {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

constexpr std::string_view kHeader = R"(
struct mutex { int owner; };
struct folio { unsigned long flags; };
struct rw_semaphore { int count; };
struct super_block { struct mutex s_sync_lock; struct rw_semaphore s_sem; };
struct operations { int (*launder)(struct folio *folio); };
struct inode { struct super_block *i_sb; const struct operations *ops; };
void folio_lock(struct folio *folio);
_Bool folio_trylock(struct folio *folio);
void folio_unlock(struct folio *folio);
void folio_wait_writeback(struct folio *folio);
void mutex_lock(struct mutex *lock);
void mutex_unlock(struct mutex *lock);
void down_read(struct rw_semaphore *lock);
void downgrade_write(struct rw_semaphore *lock);
void folio_wait_locked(struct folio *folio);
void folio_mark_dirty_lock(struct folio *folio);
void start_removing_dentry(struct inode *parent);
void schedule(void);
void truncate(struct inode *inode, struct folio *folio);
void kill_anon_super(struct super_block *sb);
void unread(void);
void settled(void);
)";

absl::StatusOr<std::unique_ptr<clang::ASTUnit>> Parsed(std::string_view text,
                                                       std::string_view file) {
  return ParseUnit(absl::StrCat(kHeader, text), {"-std=gnu11"}, file);
}

// The rows where fs/fuse has `fuse`, and the rest of the kernel `code`.
std::vector<std::string> RowsOf(std::string_view fuse, std::string_view code) {
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> ours =
      Parsed(fuse, "fs/fuse/dir.c");
  absl::StatusOr<std::unique_ptr<clang::ASTUnit>> rest =
      Parsed(code, "mm/truncate.c");
  if (!ours.ok() || !rest.ok()) {
    return {ours.status().ToString(), rest.status().ToString()};
  }
  std::vector<clang::ASTContext *> units = {&(*ours)->getASTContext()};
  std::vector<clang::ASTContext *> others = {&(*rest)->getASTContext()};
  return OutsideWaitRows("k", units, others, "", {}, {});
}

constexpr std::string_view kCalls = R"(
static void helper(struct inode *inode, struct folio *folio) {
  truncate(inode, folio);
}
void fuse_change(struct inode *inode, struct folio *folio) {
  helper(inode, folio);
}
)";

// By a static function of the other file, which one of fs/fuse's own has the
// name of; what only tries, or lets go, waits for nothing.
TEST(OutsideWaits, OfWhatItLeadsTo) {
  EXPECT_THAT(RowsOf(kCalls, R"(
static void helper(struct folio *folio) {
  folio_lock(folio);
  folio_wait_writeback(folio);
  folio_unlock(folio);
}
void truncate(struct inode *inode, struct folio *folio) {
  if (folio_trylock(folio)) folio_unlock(folio);
  mutex_lock(&inode->i_sb->s_sync_lock);
  helper(folio);
  mutex_unlock(&inode->i_sb->s_sync_lock);
}
)"),
              ElementsAre("k locks fs/fuse/dir.c:fuse_change | may wait in "
                          "truncate",
                          "k outside truncate | may wait for folio.flags, "
                          "super_block.s_sync_lock | may wait in "
                          "folio_wait_writeback"));
}

// What calls back, and what hands a function to another to call.
TEST(OutsideWaits, OfWhatItCallsThroughAPointer) {
  EXPECT_THAT(RowsOf(kCalls, R"(
static void each(void (*action)(void)) { action(); }
static void sleeps(void) { schedule(); }
void truncate(struct inode *inode, struct folio *folio) {
  inode->ops->launder(folio);
  each(sleeps);
}
)"),
              ElementsAre("k locks fs/fuse/dir.c:fuse_change | may wait in "
                          "truncate",
                          "k outside truncate | may wait in schedule | may "
                          "call action, operations.launder"));
}

// What fs/fuse waits for itself, where no lock has a name; what ends a super
// block waits for more than its name says.
TEST(OutsideWaits, OfWhatHasANameOfItsOwn) {
  EXPECT_THAT(RowsOf(R"(
void fuse_wait(struct folio *folio, struct super_block *sb) {
  folio_lock(folio);
  folio_wait_writeback(folio);
  kill_anon_super(sb);
}
)",
                     R"(
void kill_anon_super(struct super_block *sb) { schedule(); }
)"),
              ElementsAre("k locks fs/fuse/dir.c:fuse_wait | may wait in "
                          "folio_wait_writeback, kill_anon_super",
                          "k outside kill_anon_super | may wait in schedule"));
}

// The row of a function with `body` in the rest of the kernel.
std::string RowWith(std::string_view body) {
  std::vector<std::string> rows = RowsOf(kCalls, absl::StrCat(R"(
extern struct mutex *given;
extern void (*picked)(void);
static void (*pick(void))(void) { return picked; }
void slow(void) __attribute__((warning("slow")));
static void nowhere(void);
static void quiet(void) {}
static void let_go(struct folio **held) { folio_wait_writeback(*held); }
void truncate(struct inode *inode, struct folio *folio) { )",
                                                              body, " }"));
  for (std::string_view row : rows) {
    if (absl::ConsumePrefix(&row, "k outside truncate | ")) {
      return std::string(row);
    }
  }
  return "no row";
}

// What does more than to take a lock is followed too, and has no body here.
TEST(OutsideWaits, OfEachKindOfCall) {
  constexpr std::string_view kUnread = "may come to what is not read";
  for (const auto &[body, row] :
       std::vector<std::pair<std::string_view, std::string>>{
           {"mutex_lock(given);", "may wait for a lock that is not known"},
           {"down_read(&inode->i_sb->s_sem);",
            "may wait for shared super_block.s_sem"},
           {"folio_wait_locked(folio);", "may wait for folio.flags"},
           {"folio_mark_dirty_lock(folio);",
            absl::StrCat("may wait for folio.flags | ", kUnread)},
           {"start_removing_dentry(inode);",
            absl::StrCat("may wait for inode.i_rwsem | ", kUnread)},
           {"pick()();", "may call what is not known"},
           {"slow();", std::string(kUnread)},
           {"nowhere();", std::string(kUnread)},
           // include/linux/cleanup.h: what runs at the end of a scope.
           {"struct folio *held __attribute__((cleanup(let_go))) = folio;",
            "may wait in folio_wait_writeback"},
           // Assembly that goes on elsewhere, and where an address may have no
           // page.
           {R"(asm("771: call __sw_hweight64\n772:");)", std::string(kUnread)},
           {R"(asm("call *%0" : : "r"(picked));)",
            "may call what is not known"},
           {R"(asm("1: mov %0, %0\n .pushsection \"__ex_table\",\"a\"" : :
                 "r"(folio));)",
            "may call what handles a fault"},
           // A function that is an operand is called by its name.
           {R"(asm("call %c[to]" : : [to] "i"(quiet));)", "no row"},
           {R"(asm("call %P1" : : "r"(folio), "i"(&nowhere));)",
            std::string(kUnread)},
           {R"(asm("call %c[to]" : : [to] "i"(4));)",
            "may call what is not known"},
           {R"(asm("call %c[to]" : [to] "=m"(folio));)",
            "may call what is not known"},
           {R"(asm("call %c0" : : "m"(picked));)",
            "may call what is not known"},
           {R"(asm goto("call %c[out]" : : : : out); out:;)",
            "may call what is not known"},
           {R"(asm("call %rax");)", "may call what is not known"},
           {R"(asm goto("1: jmp %l[out]\n jmp 1b" : : : : out); out:;)",
            "no row"},
           {R"(asm("callq nowhere");)", std::string(kUnread)},
           {R"(asm("1: cbnz %w0, 1b" : : "r"(4));)", "no row"},
           {R"(asm("cbnz %w0, nowhere" : : "r"(4));)", std::string(kUnread)},
           {R"(asm("1: jmp 2f # as this\n jmp 2f // or this\n2:");)", "no row"},
           {R"(asm("# call nowhere\n // call nowhere\n 2: rep; nop");)",
            "no row"},
           // An instruction that is not known may go anywhere.
           {R"(asm("iret");)", "may call what `iret` does"},
           {R"(asm("loop nowhere");)", "may call what `loop nowhere` does"},
           {R"(asm("lock loop 1f\n1:");)", "may call what `loop 1f` does"},
           {R"(asm(".pushsection .text.more; .byte 1; .popsection");)",
            "may call what `.byte 1` does"},
           {R"(asm(".section .more, \"ax\"; .long 1\n.previous");)",
            "may call what `.long 1` does"},
           {R"(asm(".pushsection; .long 1");)", "may call what `.long 1` does"},
           {R"(asm(".byte 0x0f, 0x0c");)",
            "may call what `.byte 0x0f 0x0c` does"},
           {R"(asm("x\\n .req w\\n\n wx\\n .req x\\n");)", "no row"},
           {R"(asm(".inst 0x14000000");)",
            "may call what `.inst 0x14000000` does"},
           {R"(asm(".skip 4");)", "may call what `.skip 4` does"},
           {R"(asm("1:nop; .skip 4, 0x90; .inst 0xd503201f; .popsection");)",
            "no row"},
           {R"(asm(".pushsection __more, \"a\"; .long 1b; .popsection");)",
            "no row"},
           {R"(asm(".macro more, a\n mov 1, \\a\n.endm\nmore %eax");)",
            "no row"},
           {R"(asm("more %eax; .macro; .endm");)",
            "may call what `more %eax` does"},
           {"downgrade_write(&inode->i_sb->s_sem);"
            " __builtin_prefetch(folio);",
            "no row"},
       }) {
    EXPECT_EQ(RowWith(body), row) << body;
  }
}

// What assembly calls by its name has a row as one that is called in C has.
TEST(OutsideWaits, OfWhatAssemblyCalls) {
  constexpr std::string_view kTruncate = R"(
void truncate(struct inode *inode, struct folio *folio) {
  asm("call deeper; call __get_user_%c0" : : "i"(4));
}
)";
  EXPECT_THAT(
      RowsOf(kCalls, absl::StrCat(kTruncate, R"(
void deeper(void) { schedule(); }
)")),
      ElementsAre("k locks fs/fuse/dir.c:fuse_change | may wait in "
                  "truncate",
                  "k outside __get_user_%c0 | is not read | named in "
                  "truncate",
                  "k outside deeper | may wait in schedule | named in "
                  "truncate",
                  "k outside truncate | may wait in schedule | may come to "
                  "what is not read"));
}

// Any function may have a WARN, so what handles one has one row for all.
TEST(OutsideWaits, OfWhatHandlesABug) {
  for (std::string_view bug :
       {R"(asm("1: ud2\n .pushsection __bug_table,\"aw\"");)",
        R"(asm("tne $0, %0, %1" : : "r"(0), "i"(512));)",
        R"(asm("1: .byte 0x0f, 0x0b");)",
        R"(asm("break 1"); asm("break 2");)"}) {
    EXPECT_THAT(RowsOf(absl::StrCat("void fuse_warns(void) { ", bug, " }"), ""),
                ElementsAre("k outside BUG | is not read"))
        << bug;
  }
}

// What fs/fuse itself runs with no call by a name.
TEST(OutsideWaits, OfWhatFuseRunsByNoName) {
  EXPECT_THAT(RowsOf(R"(
static void lets_go(struct inode **held) { truncate(*held, 0); }
void fuse_scope(struct inode *inode) {
  struct inode *held __attribute__((cleanup(lets_go))) = inode;
}
void settle(struct inode **held);
void fuse_theirs(struct inode *inode) {
  struct inode *held __attribute__((cleanup(settle))) = inode;
}
void fuse_by_pointer(struct inode *inode) { inode->ops->launder(0); }
void fuse_assembly(void) { asm("call deeper"); }
)",
                     ""),
              ElementsAre("k locks fs/fuse/dir.c:fuse_assembly | may wait in "
                          "deeper",
                          "k locks fs/fuse/dir.c:fuse_by_pointer | may call "
                          "operations.launder",
                          "k locks fs/fuse/dir.c:fuse_scope | may wait in "
                          "truncate",
                          "k locks fs/fuse/dir.c:fuse_theirs | may wait in "
                          "settle",
                          "k locks fs/fuse/dir.c:lets_go | may wait in "
                          "truncate",
                          "k outside deeper | is not read",
                          "k outside settle | is not read",
                          "k outside truncate | is not read"));
}

// dev.c's fuse_notify: a notification that waits names itself; and another that
// leads to the same.
TEST(OutsideWaits, OfANotification) {
  EXPECT_THAT(RowsOf(R"(
enum fuse_notify_code { FUSE_NOTIFY_DELETE = 6 };
static int fuse_notify_delete(struct inode *inode) {
  truncate(inode, 0);
  return 0;
}
static int fuse_notify(struct inode *inode, int code) {
  switch (code) {
    case FUSE_NOTIFY_DELETE:
      return fuse_notify_delete(inode);
    default:
      return -22;
  }
}
long fuse_dev_write(struct inode *inode) { return fuse_notify(inode, 6); }
void fuse_change(struct inode *inode) { truncate(inode, 0); }
)",
                     ""),
              ElementsAre("k locks fs/fuse/dir.c:fuse_change | may wait in "
                          "truncate",
                          "k locks fs/fuse/dir.c:fuse_notify_delete for "
                          "FUSE_NOTIFY_DELETE | may wait in truncate",
                          "k outside truncate | is not read"));
}

// What has no body in a file that is read, but for what no build has a call of.
TEST(OutsideWaits, SaysWhatIsNotRead) {
  EXPECT_THAT(RowsOf(kCalls, R"(
void never(void) __attribute__((error("a bug")));
void truncate(struct inode *inode, struct folio *folio) {
  if (sizeof(int) == 1) never();
  unread();
}
)"),
              ElementsAre("k locks fs/fuse/dir.c:fuse_change | may wait in "
                          "truncate",
                          "k outside truncate | may come to what is not read",
                          "k outside unread | is not read | named in "
                          "truncate"));
  EXPECT_THAT(RowsOf(kCalls, ""),
              ElementsAre("k locks fs/fuse/dir.c:fuse_change | may wait in "
                          "truncate",
                          "k outside truncate | is not read"));
}

// The names that `row` has after `word`.
std::vector<std::string> NamesAfter(std::string_view row,
                                    std::string_view word) {
  size_t at = row.find(word);
  return at == std::string_view::npos
             ? std::vector<std::string>()
             : absl::StrSplit(row.substr(at + word.size()), ", ");
}

// Those that the `outside` rows of `rows` say to lead to `unread`.
absl::btree_set<std::string> LeadingTo(std::string_view unread,
                                       const std::vector<std::string> &rows) {
  absl::btree_set<std::string> all;
  std::vector<std::string> work = {std::string(unread)};
  while (!work.empty()) {
    std::string head = absl::StrCat("k outside ", work.back(), " |");
    work.pop_back();
    auto row = absl::c_find_if(rows, [&](std::string_view one) {
      return absl::StartsWith(one, head);
    });
    if (row == rows.end()) {
      continue;
    }
    for (const std::string &by : NamesAfter(*row, " | named in ")) {
      if (all.insert(by).second) {
        work.push_back(by);
      }
    }
  }
  return all;
}

// From what is not read, back by who names it, to who leads there: each that
// does, and no other. A static function has no row, and is a part of whoever
// leads to it.
TEST(OutsideWaits, NamedInLeadsBackToWhoLeadsThere) {
  std::vector<std::string> rows = RowsOf(R"(
void fuse_change(struct inode *inode, struct folio *folio) {
  truncate(inode, folio);
  kill_anon_super(inode->i_sb);
  settled();
}
)",
                                         R"(
void other(void);
static void helper(void) { unread(); }
void deeper(void) { helper(); deeper(); }
static void twice(void) { deeper(); helper(); }
void truncate(struct inode *inode, struct folio *folio) { twice(); }
void settled(void) { schedule(); }
void kill_anon_super(struct super_block *sb) { deeper(); other(); settled(); }
)");
  EXPECT_THAT(
      rows, ElementsAre(
                "k locks fs/fuse/dir.c:fuse_change | may wait in "
                "kill_anon_super, settled, truncate",
                "k outside deeper | may come to what is not read | named in "
                "kill_anon_super, truncate",
                "k outside kill_anon_super | may wait in schedule | may come "
                "to what is not read",
                "k outside other | is not read | named in kill_anon_super",
                "k outside settled | may wait in schedule | named in "
                "kill_anon_super",
                "k outside truncate | may come to what is not read",
                "k outside unread | is not read | named in deeper, truncate"));
  EXPECT_THAT(LeadingTo("unread", rows),
              ElementsAre("deeper", "kill_anon_super", "truncate"));
  EXPECT_THAT(LeadingTo("other", rows), ElementsAre("kill_anon_super"));
}

// One with no such row waits for nothing.
TEST(OutsideWaits, NothingOfWhatOnlyReads) {
  EXPECT_THAT(RowsOf(kCalls, R"(
void truncate(struct inode *inode, struct folio *folio) { folio->flags = 0; }
)"),
              IsEmpty());
}

}  // namespace
}  // namespace dcfs

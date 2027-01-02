// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/unseen_forms.h"

#include <array>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/ParentMap.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "kernel/extract/bit_ops.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/stores.h"
#include "kernel/extract/syntax_gate.h"
#include "llvm/ADT/iterator_range.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CallExpr;
using clang::Expr;
using clang::FunctionDecl;
using clang::InitListExpr;
using clang::MemberExpr;
using clang::Stmt;

constexpr std::string_view kFuse = "fs/fuse/";
constexpr std::string_view kMessages = "include/uapi/linux/fuse.h";

// The structs of fs/fuse whose initialisers the passes read where a variable
// starts with one: what the arguments of a request are in, though not those
// (opens.cc and answers.cc read no initialiser of them), and tables of
// functions. And fuse_io_priv: end_steady.cc asks for its `async`, and refuses
// it in a struct that is filled at once by itself. And a list, which starts
// empty: answers.cc asks for what is next only in the list of the requests that
// wait for an answer, which is no variable. Those of the messages are let
// through too, but for the fields of kNamed.
constexpr auto kRead = std::to_array<std::string_view>(
    {"fuse_args_pages", "fuse_io_args", "fuse_folio_desc",
     "fuse_fill_read_data", "fuse_fill_wb_data", "fuse_chan_param",
     "fuse_iqueue_ops", "fuse_io_priv", "file_operations",
     "address_space_operations", "file_system_type", "fs_context_operations",
     "list_head"});
// Those that are not of fs/fuse, and of which each field is asked for.
constexpr auto kAsked =
    std::to_array<std::string_view>({"fuse_forget_one", "file"});

// The fields that a pass asks for by their names of the other structs that are
// not of fs/fuse, nor of its messages: a test says so (FieldsAsked). Their
// other fields are not asked what is done with them.
constexpr auto kAskedFields = std::to_array<std::string_view>({
    "address_space.a_ops",
    "address_space.host",
    "address_space.invalidate_lock",
    "address_space_operations.direct_IO",
    "address_space_operations.read_folio",
    "dentry.d_sb",
    "file.f_mapping",
    "file.f_mode",
    "file.private_data",
    "file_operations.open",
    "file_operations.release",
    "file_system_type.kill_sb",
    "folio.flags",
    "fs_context_operations.get_tree",
    "inode.i_rwsem",
    "io_uring_cmd.pdu",
    "kiocb.ki_filp",
    "list_head.next",
    "pipe_buffer.len",
    "pipe_inode_info.mutex",
    "rb_node.__rb_parent_color",
    "super_block.s_umount",
});

// The fields of the messages that a pass asks for by its name, and may find
// only where one is stored by an assignment, as opens.cc does for a RELEASE: a
// test says so (FieldsNamed).
constexpr auto kNamed = std::to_array<std::string_view>({
    "fuse_entry_out.nodeid",
    "fuse_forget_in.nlookup",
    "fuse_forget_one.nlookup",
    "fuse_in_header.len",
    "fuse_init_in.flags",
    "fuse_init_in.flags2",
    "fuse_init_out.flags",
    "fuse_init_out.flags2",
    "fuse_ioctl_out.result",
    "fuse_out_header.error",
    "fuse_release_in.fh",
});

// The file whose structs are those of the tracer, which fs/fuse only fills.
constexpr std::string_view kTrace = "/fuse_trace.h";

// What is done to a whole struct, as a row says it.
constexpr std::string_view kFills = "fills a struct at once";
constexpr std::string_view kClears = "clears a struct that may be in use";
constexpr std::string_view kCopies = "copies a struct at once";
constexpr std::string_view kBytes = "copies or fills a struct by its bytes";
struct Done {
  std::string_view where = {};  // `STRUCT in FUNC`
  std::string_view what = {};
};

// What a function does at once to a struct that is not its own, and why no pass
// says less for it.
constexpr auto kDone = std::to_array<Done>({
    // copy_ways.cc reads that a copy state starts so.
    {.where = "fuse_copy_state in fuse_copy_init", .what = kClears},
    // Each is new memory of the one caller, or a part of it.
    {.where = "fuse_conn in fuse_conn_init", .what = kClears},
    {.where = "fuse_iqueue in fuse_iqueue_init", .what = kClears},
    // New memory too, but for the inode of the VFS that it starts with.
    {.where = "fuse_inode in fuse_alloc_inode", .what = kClears},
    // What a request is made of, and its answer, before it is sent.
    {.where = "fuse_entry_out in fuse_lookup_init", .what = kClears},
    {.where = "fuse_lk_in in fuse_lk_fill", .what = kClears},
    {.where = "fuse_file_args in fuse_prepare_release", .what = kClears},
    // A variable of the callers, which is given the attributes that they have.
    {.where = "fuse_attr in fuse_statx_to_attr", .what = kClears},
    {.where = "fuse_attr in fuse_fill_attr_from_inode", .what = kFills},
    // refusals.cc reads the store in each field, for the `fails` and `refusals`
    // rows. The others ask who loads one, and take it for the server's.
    {.where = "fuse_out_header in fuse_dev_do_write", .what = kCopies},
    {.where = "fuse_out_header in fuse_uring_commit", .what = kCopies},
    // copy_whole.cc asks who stores its length while a request is read by
    // splice: this is an answer that is written so.
    {.where = "pipe_buffer in fuse_dev_splice_write", .what = kCopies},
    // hand_built.cc reads what these start with, and refuses what it does not.
    {.where = "fuse_forget_in in fuse_read_single_forget", .what = kFills},
    {.where = "fuse_in_header in fuse_read_single_forget", .what = kFills},
    {.where = "fuse_in_header in fuse_read_batch_forget", .what = kFills},
    {.where = "fuse_in_header in fuse_read_interrupt", .what = kFills},
});

// The same where nobody has looked yet what the passes say for it. Each
// function is named in row_gaps.txt: a test says so (WholesUnread).
constexpr auto kUnread = std::to_array<Done>({
    {.where = "fuse_in_header in fuse_uring_copy_to_ring", .what = kCopies},
    {.where = "fuse_in_arg in get_create_ext", .what = kCopies},
    {.where = "fuse_folio_desc in fuse_writepage_need_send", .what = kCopies},
    {.where = "fuse_folio_desc in fuse_folios_need_send", .what = kCopies},
    {.where = "fuse_folio_desc in fuse_pages_realloc", .what = kBytes},
    {.where = "fuse_dirent in fuse_add_dirent_to_cache", .what = kBytes},
});

// The functions outside fs/fuse that are given a struct as a `void *` and store
// nothing in it, `STRUCT in FUNC`: each keeps the pointer, for what takes it as
// one to that struct again. Looked up in 6.18 to 7.4.
constexpr auto kKeepers = std::to_array<std::string_view>({
    // lib/idr.c: radix_tree_iter_replace puts it in a slot. idr_find and
    // idr_remove give it to a `struct fuse_backing *`, and idr_for_each to
    // fuse_backing_free or its like.
    "fuse_backing in idr_alloc_cyclic",
    // fs/iomap/buffered-io.c: `.private = private` of the iomap_iter, which
    // nothing else there uses. fuse_iomap_read_folio_range (file.c) has it
    // back: `struct file *file = iter->private`.
    "file in iomap_file_buffered_write",
    // io_uring/rsrc.c, 7.3 on: `imu->priv = priv`, for `imu->release`, which is
    // fuse_zero_copy_release: `struct fuse_zero_copy_bvs *zc_bvs = priv`.
    "fuse_zero_copy_bvs in io_buffer_register_bvec",
    // include/linux/delayed_call.h: `call->arg = arg`, for `call->fn`, which is
    // page_put_link (fs/namei.c) in fuse_get_link: `folio_put(arg)`.
    "folio in set_delayed_call",
    // drivers/dax/super.c, fs/fuse 7.4: a cmpxchg of `dax_dev->holder_data`.
    // fuse_dax_notify_failure has it back: `fb = dax_holder(daxdev)`.
    "fuse_backing in fs_dax_get",
    "fuse_backing in fs_put_dax",
});

// Those that free what they are given: nobody asks what is in it then, and who
// is given it next finds anything there. The passes that read a start as 0 want
// ___GFP_ZERO_BIT, or kzalloc's name. kfree_rcu (rcupdate.h) calls the second.
constexpr auto kEnds =
    std::to_array<std::string_view>({"kmem_cache_free", "kvfree_call_rcu"});

// What runs on a local that points to a struct as it goes out of scope, and why
// no pass says less for it: no statement calls it (CleanupsOf).
constexpr auto kCleanups = std::to_array<std::string_view>({
    // As those of kEnds.
    "__free_kfree",
    // fs/fuse 7.3, dev.h: fuse_chan_free, of one that no connection has yet. It
    // frees it and its lists, and stores nothing.
    "__free_fuse_chan_free",
    // fs/fuse 7.3, fuse_parse_param: the /dev/fuse that is mounted, of which
    // fuse_opt_fd has a reference of its own.
    "__free_fput",
});

// The macros whose assembly has a pointer that it is given as the number to
// store or to compare, or the one that it loads, and does nothing to what that
// points to: include/linux/atomic/atomic-instrumented.h, asm-generic/barrier.h
// and rcupdate.h.
constexpr auto kOfPointers = std::to_array<std::string_view>(
    {"xchg", "cmpxchg", "smp_load_acquire", "smp_store_release",
     "rcu_assign_pointer"});

// Those whose first argument is memory of the server, not of the kernel.
constexpr auto kToServer = std::to_array<std::string_view>({"copy_to_user"});

// Those that are not run, and only say what the compiler knows of what they are
// given: rcu_assign_pointer asks so of a pointer. Clang has no prototype of it.
constexpr auto kNotRun =
    std::to_array<std::string_view>({"__builtin_constant_p"});

// Those that only give the structs of an array another order.
constexpr auto kMovers = std::to_array<std::string_view>({"sort"});

// The fields that no pass asks for by its name, so a struct may have them from
// where no pass looks: a test says so (FieldsUnasked). What runs the paths of a
// function reads what its variables start with.
constexpr auto kUnasked = std::to_array<std::string_view>({
    // What a read of one folio starts with.
    "fuse_args.out_pages",
    "fuse_args.page_zeroing",
    // An extent of a backing file, which fuse_ext_map_finish sorts.
    "fuse_iext.start",
    "fuse_iext.end",
    "fuse_iext.backing",
    "fuse_iext.backing_offset",
});

// The fields of the kernels of which an address goes where a store to it has no
// name, or `FIELD in FUNC` where that is so in one function only, and why no
// pass says less for it. One that is not here is refused, so a pass that begins
// to ask who stores one of these by its name has to take it out: a test says so
// (FieldsStoredUnseen).
constexpr auto kAddressed = std::to_array<std::string_view>({
    // init_flags.cc sees what WRITE_ONCE, smp_store_release and the assembly of
    // an architecture store in, and no other pass asks for these.
    "fuse_conn.congestion_threshold",
    "fuse_chan.congestion_threshold",
    "fuse_chan.initialized",
    "fuse_conn.ring",
    "fuse_chan.ring",
    "fuse_ring.ready",
    // syntax_gate.cc takes only a WRITE_ONCE of a constant table.
    "fuse_iqueue.ops",
    // No pass asks who stores these: the lists of syncfs and of the forgets,
    // the file of a passthrough, which attributes are old, the connection of an
    // open /dev/fuse, who has a SIGIO, what part of a folio a request is for,
    // how long a pattern of extents is.
    "fuse_conn.curr_bucket",
    "fuse_forget_link.next",
    "fuse_inode.fb",
    "fuse_inode.inval_mask",
    "fuse_dev.fc",
    "fuse_dev.chan",
    "fuse_iqueue.fasync",
    "fuse_args_pages.descs",
    "fuse_backing.cycle_length",
    // The number that ilookup5 gives back to fuse_inode_eq, which reads it.
    "fuse_inode_handle.nodeid in fuse_get_dentry",
    // That of the /dev/fuse that is mounted, and of no file of the mount.
    "file.private_data in fuse_fill_super",
    "file.private_data in fuse_dev_ioctl_sync_init",
});

// Those of kAddressed that init_flags.cc or syntax_gate.cc does ask for: a
// store to one has to be in sight of where its address is taken (IsStoreSeen).
constexpr auto kStoresSeen = std::to_array<std::string_view>({
    "fuse_conn.congestion_threshold",
    "fuse_chan.congestion_threshold",
    "fuse_chan.initialized",
    "fuse_conn.ring",
    "fuse_chan.ring",
    "fuse_ring.ready",
    "fuse_iqueue.ops",
});

// The fields of which one bit is stored by itself (bit_ops.h). One that is not
// here is refused, so a pass that asks who stores one of these by its name has
// to know those functions: a test says so (FieldsOfBits).
constexpr auto kBits =
    std::to_array<std::string_view>({"fuse_req.flags", "fuse_inode.state"});

// The fields that a function of fs/fuse stores a function in, and another
// calls: each other one is called only where it has what a table that is a
// variable of a file starts with, which is who the passes take it to be.
constexpr auto kFollowed = std::to_array<std::string_view>({
    // end_once.h is about this one.
    "fuse_args.end",
    // It has fuse_free_conn, which frees a connection that nobody has: no row
    // is about that.
    "fuse_conn.release",
});

std::string_view NameOfRecord(const clang::RecordDecl &record) {
  return record.getName();
}

// Whether all that `e` says is 0.
bool IsZero(const Expr *absl_nonnull e, const clang::ASTContext &context) {
  std::vector<const Expr *> left = {e};
  while (!left.empty()) {
    const Expr *one = left.back();
    left.pop_back();
    if (const auto *list = llvm::dyn_cast<InitListExpr>(one)) {
      absl::c_copy(list->inits(), std::back_inserter(left));
    } else if (!llvm::isa<clang::ImplicitValueInitExpr>(one) &&
               ConstantOf(one->IgnoreParenCasts(), context) != 0) {
      return false;
    }
  }
  return true;
}

// The struct that `m`, a member of a member, is in a variable of; null where it
// is in memory that a pointer leads to.
const clang::VarDecl *absl_nullable VariableAround(
    const MemberExpr *absl_nonnull m) {
  while (!m->isArrow()) {
    const MemberExpr *in = MemberOf(m->getBase());
    if (in == nullptr) {
      return NamedVariable(m->getBase());
    }
    m = in;
  }
  return nullptr;
}

// The fields of a pointer to a function that `s`, of a function, stores in, or
// that a struct which it makes starts with.
std::vector<std::string> GivenFunctions(const Stmt *absl_nonnull s) {
  std::vector<std::string> given;
  auto add = [&](const clang::FieldDecl *absl_nonnull field) {
    if (field->getType()->isFunctionPointerType()) {
      given.push_back(NameOfField(field));
    }
  };
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
  const MemberExpr *to = assign == nullptr || !assign->isAssignmentOp()
                             ? nullptr
                             : MemberOf(assign->getLHS());
  if (to != nullptr) {
    add(FieldOf(to));
  }
  const auto *list = llvm::dyn_cast<InitListExpr>(s);
  const clang::RecordDecl *made =
      list == nullptr ? nullptr : list->getType()->getAsRecordDecl();
  if (made != nullptr && !IsZero(list, made->getASTContext())) {
    absl::c_for_each(made->fields(), add);
  }
  return given;
}

// Whether `name` is of a struct that has a field of kAskedFields.
bool IsAskedByField(std::string_view name) {
  return absl::c_any_of(kAskedFields, [&](std::string_view field) {
    return field.substr(0, field.find('.')) == name;
  });
}

bool IsUnasked(const clang::FieldDecl *absl_nonnull field) {
  return absl::c_linear_search(kUnasked, NameOfField(field));
}

// The pointers that `given` may be, or be some bytes or elements beside, also
// where it is made by numbers.
std::vector<const Expr *> PointersIn(const Expr *absl_nonnull given) {
  std::vector<const Expr *> pointers;
  std::vector<const Expr *> left = {given};
  while (!left.empty()) {
    const Expr *at = SeenThrough(left.back());
    left.pop_back();
    const auto *sum = llvm::dyn_cast<clang::BinaryOperator>(at);
    const auto *either = llvm::dyn_cast<clang::ConditionalOperator>(at);
    const auto *first = llvm::dyn_cast<clang::BinaryConditionalOperator>(at);
    if (sum != nullptr && (sum->isAdditiveOp() || sum->isBitwiseOp())) {
      left.insert(left.end(), {sum->getLHS(), sum->getRHS()});
    } else if (either != nullptr) {
      left.insert(left.end(), {either->getTrueExpr(), either->getFalseExpr()});
    } else if (first != nullptr) {
      left.insert(left.end(), {first->getCommon(), first->getFalseExpr()});
    } else if (at->getType()->isPointerType()) {
      pointers.push_back(at);
    }
  }
  return pointers;
}

// Whether `call` gives its argument `index` as a `void *` to what may store
// there, or to what does not say how it takes it.
bool HandsOut(const CallExpr &call, unsigned index) {
  const auto *type = call.getCallee()
                         ->getType()
                         ->getPointeeType()
                         ->getAs<clang::FunctionProtoType>();
  if (type == nullptr) {
    return true;
  }
  if (index >= type->getNumParams()) {
    return false;
  }
  clang::QualType parameter = type->getParamType(index);
  return parameter->isVoidPointerType() &&
         !parameter->getPointeeType().isConstQualified();
}

// Whether a `type` has room for a pointer, also as a number.
bool HasRoom(clang::QualType type, const clang::ASTContext &context) {
  return type->isPointerType() || type->isRecordType() ||
         (type->isIntegerType() && context.getTypeSize(type) >=
                                       context.getTypeSize(context.VoidPtrTy));
}

// Whether `call` may give back a pointer that it is given as its argument
// `index`, as memchr and PTR_ERR do, or store it where another argument points,
// as simple_strtoul does: without its const then.
bool MayGiveBack(const CallExpr &call, unsigned index,
                 const clang::ASTContext &context) {
  if (HasRoom(call.getType(), context)) {
    return true;
  }
  for (unsigned i = 0; i < call.getNumArgs(); ++i) {
    clang::QualType to = call.getArg(i)->getType()->getPointeeType();
    if (i != index && !to.isNull() && !to.isConstQualified() &&
        (to->isVoidType() || HasRoom(to, context))) {
      return true;
    }
  }
  return false;
}

// Finds the forms in one body, or one initialiser.
class Forms {
 public:
  // `body` is that of `by`, a function or a variable, and `given` are the
  // GivenFunctions of each function.
  Forms(const FuseProgram &fuse, const absl::btree_set<std::string> &given,
        const clang::NamedDecl &by, const Stmt *absl_nonnull body)
      : fuse_(fuse),
        given_(given),
        context_(by.getASTContext()),
        by_(by.getName()),
        body_(body),
        // ParentMap takes no const, and changes nothing.
        parents_(const_cast<Stmt *>(body)) {}

  void Check(const Stmt *absl_nonnull s);
  const absl::btree_set<std::string> &found() const { return found_; }

 private:
  void Refuse(const Stmt &s, std::string_view why) {
    found_.insert(absl::StrCat("`", SourceText(s, context_), "` ", why));
  }
  bool IsOfFuse(const clang::RecordDecl *absl_nonnull record) const {
    return absl::StartsWith(fuse_.FileOf(record), kFuse);
  }
  // `type` when it is a struct that a pass may ask for a field of by its name,
  // or one that has no name and is of fs/fuse; else null.
  const clang::RecordDecl *absl_nullable Asked(clang::QualType type) const;
  // Whether a pass may ask for `field` by its name.
  bool IsAsked(const clang::FieldDecl *absl_nonnull field) const;
  // Refuses `s`, which does `what` to a whole `record`, but for what is known
  // of this function.
  void RefuseWhole(const Stmt &s, const clang::RecordDecl &record,
                   std::string_view what);
  bool IsStart(const InitListExpr &list, const clang::RecordDecl &record) const;
  void CheckCall(const CallExpr &call);
  // What `call` does to the structs that it is given.
  void CheckArguments(const CallExpr &call);
  std::string_view DoneTo(const Expr *absl_nonnull given,
                          const clang::RecordDecl &record, const CallExpr &call,
                          unsigned index) const;
  // That of `call`, which is by the field `by`.
  void CheckGiven(const CallExpr &call, const MemberExpr &by);
  // What is done with `m`, when it is a number or a pointer, or in an array of
  // them, is what a pass reads.
  void CheckField(const MemberExpr &m);
  const Expr *absl_nullable ScalarOf(const MemberExpr &m) const;
  void CheckAddress(const clang::UnaryOperator &e,
                    const clang::FieldDecl *absl_nonnull field);
  // What runs as the variables of `declares` go out of scope.
  void CheckCleanups(const clang::DeclStmt &declares);
  void CheckAssembly(const clang::AsmStmt &assembly);
  bool IsGivenWhole(const Expr *absl_nonnull operand) const;
  // `e` is a whole `record`, which is Asked for.
  void CheckWhole(const Expr &e, const clang::RecordDecl &record);
  bool LeavesAsIs(const Expr *absl_nonnull address,
                  const Stmt *absl_nullable by) const;
  bool IsSeen(const Expr *absl_nonnull address) const;
  bool IsOfOne(const Expr *absl_nonnull address) const;
  bool IsUseSeen(const Expr *absl_nonnull one, clang::QualType whole,
                 std::vector<const Expr *> &left) const;
  bool IsStoreSeen(const Expr *absl_nonnull address) const;
  std::vector<const Expr *> UsesAfter(const Expr *absl_nonnull address) const;

  const FuseProgram &fuse_;
  const absl::btree_set<std::string> &given_;
  const clang::ASTContext &context_;
  std::string by_;
  const Stmt *absl_nonnull body_;
  clang::ParentMap parents_;
  absl::btree_set<std::string> found_;
};

const clang::RecordDecl *absl_nullable Forms::Asked(
    clang::QualType type) const {
  const clang::RecordDecl *record = type->getAsRecordDecl();
  return record != nullptr && !absl::EndsWith(fuse_.FileOf(record), kTrace) &&
                 (IsOfFuse(record) || fuse_.FileOf(record) == kMessages ||
                  absl::c_linear_search(kAsked, NameOfRecord(*record)) ||
                  IsAskedByField(NameOfRecord(*record)))
             ? record
             : nullptr;
}

bool Forms::IsAsked(const clang::FieldDecl *absl_nonnull field) const {
  return IsOfFuse(field->getParent()) || fuse_.FileOf(field) == kMessages ||
         absl::c_linear_search(kAsked, OwnerOf(field)) ||
         absl::c_linear_search(kAskedFields, NameOfField(field));
}

void Forms::RefuseWhole(const Stmt &s, const clang::RecordDecl &record,
                        std::string_view what) {
  std::string where = absl::StrCat(NameOfRecord(record), " in ", by_);
  auto is = [&](const Done &one) {
    return one.where == where && one.what == what;
  };
  if (absl::c_none_of(kDone, is) && absl::c_none_of(kUnread, is)) {
    Refuse(s, what);
  }
}

// Whether `list`, which makes a `record`, is what a variable starts with, and
// the passes read it there, or ask for nothing that it fills; or is a part
// without a name of a list, which is asked itself.
bool Forms::IsStart(const InitListExpr &list,
                    const clang::RecordDecl &record) const {
  std::string_view name = NameOfRecord(record);
  bool is_by_field =
      (fuse_.FileOf(&record) == kMessages || IsAskedByField(name)) &&
      !absl::c_linear_search(kAsked, name);
  const Stmt *around = parents_.getParentIgnoreParenCasts(&list);
  if (name.empty() && llvm::isa_and_nonnull<InitListExpr>(around)) {
    return true;
  }
  while (llvm::isa_and_nonnull<InitListExpr>(around)) {
    around = parents_.getParentIgnoreParenCasts(around);
  }
  // That of a variable of a file is in nothing.
  return (around == nullptr || llvm::isa<clang::DeclStmt>(around)) &&
         (name.empty() || absl::c_linear_search(kRead, name) ||
          absl::c_all_of(InitialsOf(&list), [&](const Initial &one) {
            return IsUnasked(one.field) || IsZero(one.value, context_) ||
                   (is_by_field &&
                    !absl::c_linear_search(kNamed, NameOfField(one.field)) &&
                    !absl::c_linear_search(kAskedFields,
                                           NameOfField(one.field)));
          }));
}

// Whether a macro that is not of fs/fuse has what is at `at` in its own text.
bool IsOfHeader(clang::SourceLocation at, const clang::ASTContext &context) {
  const clang::SourceManager &files = context.getSourceManager();
  return at.isMacroID() &&
         !absl::StrContains(
             files.getPresumedLoc(files.getSpellingLoc(at)).getFilename(),
             kFuse);
}

// Whether `lvalue` itself is an output of `assembly`.
bool IsOutput(const Expr *absl_nonnull lvalue, const clang::AsmStmt &assembly) {
  return absl::c_any_of(
      llvm::make_range(assembly.begin_outputs(), assembly.end_outputs()),
      [&](const Expr *absl_nonnull one) {
        return one->IgnoreParens() == lvalue;
      });
}

// Whether `s` is of smp_load_acquire itself, and not of one that fs/fuse wrote.
// That of arm64 is assembly that is
// given what it loads as it is in memory.
bool IsOfLoad(const Stmt &s, const clang::ASTContext &context) {
  return IsOfHeader(s.getBeginLoc(), context) &&
         MacroThatHas(s, context) == "smp_load_acquire";
}

// Whether `by`, what has `lvalue` in it, only loads what is there. Assembly
// that is given it in memory, and not its value, may store there and not say
// so, as the __put_user_goto of x86 does.
bool IsRead(const Expr *absl_nonnull lvalue, const Stmt *absl_nullable by,
            const clang::ASTContext &context) {
  if (const auto *cast = llvm::dyn_cast_or_null<clang::CastExpr>(by)) {
    return cast->getCastKind() == clang::CK_LValueToRValue;
  }
  if (const auto *assembly = llvm::dyn_cast_or_null<clang::AsmStmt>(by)) {
    return !IsOutput(lvalue, *assembly) && IsOfLoad(*assembly, context);
  }
  return llvm::isa_and_nonnull<clang::UnaryExprOrTypeTraitExpr>(by);
}

// Whether `by`, what has `lvalue` in it, is a store there that stores.h reads.
bool IsStored(const Expr *absl_nonnull lvalue, const Stmt *absl_nonnull by) {
  const auto *assembly = llvm::dyn_cast<clang::AsmStmt>(by);
  return assembly == nullptr ? !StoredBy(by).empty()
                             : IsOutput(lvalue, *assembly);
}

// Whether `f` does no more with `at`, a pointer that it is given, than load
// what is there. That it points to a const does not say so: a cast takes that
// away.
bool OnlyLoads(const FuseFunction &f, const clang::ParmVarDecl &at) {
  // ParentMap takes no const, and changes nothing.
  clang::ParentMap parents(const_cast<Stmt *>(f.decl->getBody()));
  return absl::c_all_of(f.stmts, [&](const Stmt *absl_nonnull s) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    if (ref == nullptr || ref->getDecl() != &at || !parents.hasParent(s)) {
      return true;
    }
    const auto *there =
        llvm::dyn_cast_or_null<Expr>(parents.getParentIgnoreParenCasts(ref));
    const auto *through = llvm::dyn_cast_or_null<clang::UnaryOperator>(there);
    return there != nullptr &&
           (llvm::isa<clang::ArraySubscriptExpr>(there) ||
            (through != nullptr && through->getOpcode() == clang::UO_Deref)) &&
           IsRead(there, parents.getParentIgnoreParens(there),
                  at.getASTContext());
  });
}

// The field that `address` is the address of; empty for none.
std::string NameOfAddressed(const Expr *absl_nonnull address) {
  const Expr *at = AddressedBy(address);
  return at == nullptr ? "" : NameOfLvalue(at);
}

// Whether `by`, what has `address` of a field in it, leaves the field as it is,
// or is a function of bits, which each pass that asks for one of kBits knows.
bool Forms::LeavesAsIs(const Expr *absl_nonnull address,
                       const Stmt *absl_nullable by) const {
  if (const auto *e = llvm::dyn_cast_or_null<clang::BinaryOperator>(by)) {
    return e->isComparisonOp();
  }
  if (const auto *declares = llvm::dyn_cast_or_null<clang::DeclStmt>(by)) {
    return IsOfLoad(*declares, context_);
  }
  const auto *call = llvm::dyn_cast_or_null<CallExpr>(by);
  const FunctionDecl *callee =
      call == nullptr ? nullptr : call->getDirectCallee();
  if (callee == nullptr) {
    return false;
  }
  if (std::optional<BitOp> op = BitOpOf(NameOf(callee)); op.has_value()) {
    return (op->asks && !op->to.has_value()) ||
           absl::c_linear_search(kBits, NameOfAddressed(address));
  }
  for (unsigned i = 0; i < callee->getNumParams(); ++i) {
    if (call->getArg(i)->IgnoreParenCasts() == address) {
      clang::QualType type = callee->getParamDecl(i)->getType();
      const FuseFunction *ours = fuse_.Ours(callee);
      return type->isPointerType() &&
             type->getPointeeType().isConstQualified() &&
             (ours == nullptr ? !MayGiveBack(*call, i, context_)
                              : OnlyLoads(*ours, *ours->decl->getParamDecl(i)));
    }
  }
  return false;
}

// Whether what is done with `address`, one of a field, leaves the field as it
// is, also as `*&x`.
bool Forms::IsSeen(const Expr *absl_nonnull address) const {
  for (;;) {
    const Stmt *by = parents_.getParentIgnoreParenCasts(address);
    const auto *through = llvm::dyn_cast_or_null<clang::UnaryOperator>(by);
    if (through == nullptr || through->getOpcode() != clang::UO_Deref) {
      return LeavesAsIs(address, by);
    }
    const Stmt *use = parents_.getParentIgnoreParens(through);
    const auto *again = llvm::dyn_cast_or_null<clang::UnaryOperator>(use);
    if (again == nullptr || again->getOpcode() != clang::UO_AddrOf) {
      return IsRead(through, use, context_);
    }
    address = again;
  }
}

// Whether `decl` is a variable that starts with `address`.
bool StartsWithAddress(const clang::Decl *absl_nonnull decl,
                       const Expr *absl_nonnull address) {
  const auto *var = llvm::dyn_cast<clang::VarDecl>(decl);
  return var != nullptr && var->hasInit() &&
         var->getInit()->IgnoreParenCasts() == address;
}

// Where the body names a variable that starts with `address`, but for what is
// in a type.
std::vector<const Expr *> Forms::UsesAfter(
    const Expr *absl_nonnull address) const {
  Statements all;
  // It takes no const, and changes nothing.
  all.TraverseStmt(const_cast<Stmt *>(body_));
  std::vector<const Expr *> uses;
  for (const Stmt *s : all.all) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    if (ref != nullptr && StartsWithAddress(ref->getDecl(), address) &&
        parents_.hasParent(ref)) {
      uses.push_back(ref);
    }
  }
  return uses;
}

// Whether what is done with `one`, the address of a field that is a `whole`, is
// seen. Adds to `left` what else is that address then.
bool Forms::IsUseSeen(const Expr *absl_nonnull one, clang::QualType whole,
                      std::vector<const Expr *> &left) const {
  const Stmt *by = parents_.getParentIgnoreParenCasts(one);
  if (llvm::isa_and_nonnull<clang::DeclStmt>(by)) {
    absl::c_copy(UsesAfter(one), std::back_inserter(left));
    return CleanupsOf(*by).empty();
  }
  const auto *through = llvm::dyn_cast_or_null<clang::UnaryOperator>(by);
  if (through == nullptr || through->getOpcode() != clang::UO_Deref) {
    return LeavesAsIs(one, by);
  }
  if (!clang::ASTContext::hasSameUnqualifiedType(through->getType(), whole)) {
    return false;
  }
  const Stmt *use = parents_.getParentIgnoreParens(through);
  const auto *again = llvm::dyn_cast_or_null<clang::UnaryOperator>(use);
  if (again != nullptr && again->getOpcode() == clang::UO_AddrOf) {
    left.push_back(again);
    return true;
  }
  return IsRead(through, use, context_) || IsStored(through, use);
}

// Whether each store at `address`, one of a field, is one that stores.h reads:
// at `*&x`, or at `*p` where `p` is a local that starts with the address, as
// the smp_store_release of an architecture has it. init_flags.cc reads those
// too. Each is of the whole field: one of another type may be of more, or of a
// part. What runs as such a local goes out of scope is a store of its own.
bool Forms::IsStoreSeen(const Expr *absl_nonnull address) const {
  clang::QualType whole = address->getType()->getPointeeType();
  std::vector<const Expr *> left = {address};
  while (!left.empty()) {
    const Expr *one = left.back();
    left.pop_back();
    if (!IsUseSeen(one, whole, left)) {
      return false;
    }
  }
  return true;
}

// `m`, or the element of it where it is an array that one is taken of by its
// index; null when that is no number and no pointer. What is done with an array
// by its name alone is not asked (row_gaps.txt, G23).
const Expr *absl_nullable Forms::ScalarOf(const MemberExpr &m) const {
  const Expr *at = &m;
  while (at->getType()->isArrayType()) {
    const auto *element = llvm::dyn_cast_or_null<clang::ArraySubscriptExpr>(
        parents_.getParentIgnoreParenCasts(at));
    if (element == nullptr) {
      return nullptr;
    }
    at = element;
  }
  return at->getType()->isScalarType() ? at : nullptr;
}

void Forms::CheckField(const MemberExpr &m) {
  const clang::FieldDecl *field = FieldOf(&m);
  const Expr *at = ScalarOf(m);
  if (at == nullptr || !IsAsked(field)) {
    return;
  }
  // No body and no initialiser is a field as it is, so something is around it.
  const Stmt *by = parents_.getParentIgnoreParens(at);
  const auto *e = llvm::dyn_cast<clang::UnaryOperator>(by);
  if (e != nullptr && e->getOpcode() == clang::UO_AddrOf) {
    CheckAddress(*e, field);
  } else if (!IsRead(at, by, context_) &&
             (llvm::isa<clang::AsmStmt>(by) || StoredBy(by).empty()) &&
             // No pass can ask for one of a struct that has no name, as the
             // get_user of an architecture makes one.
             !OwnerOf(field).empty()) {
    Refuse(*at, absl::StrCat("is ", NameOfField(field),
                             ", and is neither loaded nor stored by its name"));
  }
}

// Whether what is stored where a `pointer` leads is as large as a `whole`.
// Nothing is stored in a `void`, and a number leads nowhere.
bool IsAsLarge(clang::QualType pointer, clang::QualType whole,
               const clang::ASTContext &context) {
  clang::QualType at = pointer->getPointeeType();
  return at.isNull() || at->isVoidType() ||
         (!at->isIncompleteType() &&
          context.getTypeSize(at) == context.getTypeSize(whole));
}

// Whether `address`, one of a field, stays one of what is as large as the
// field, and of that alone: no element beside it is taken.
bool Forms::IsOfOne(const Expr *absl_nonnull address) const {
  const Stmt *by = parents_.getParent(address);
  while (llvm::isa_and_nonnull<clang::ParenExpr, clang::CastExpr>(by)) {
    if (!IsAsLarge(llvm::cast<Expr>(by)->getType(),
                   address->getType()->getPointeeType(), context_)) {
      return false;
    }
    by = parents_.getParent(by);
  }
  const auto *sum = llvm::dyn_cast_or_null<clang::BinaryOperator>(by);
  return !llvm::isa_and_nonnull<clang::ArraySubscriptExpr>(by) &&
         (sum == nullptr || !sum->isAdditiveOp());
}

void Forms::CheckAddress(const clang::UnaryOperator &e,
                         const clang::FieldDecl *absl_nonnull field) {
  std::string name = NameOfField(field);
  bool is_known =
      absl::c_linear_search(kStoresSeen, name)
          ? IsStoreSeen(&e)
          : (absl::c_linear_search(kAddressed, name) ||
             absl::c_linear_search(kAddressed,
                                   absl::StrCat(name, " in ", by_))) &&
                IsOfOne(&e);
  if (!is_known && !IsSeen(&e)) {
    Refuse(e, absl::StrCat("is the address of ", name,
                           ", and goes where a store to it has no name"));
  }
}

// What `call`, of a function outside fs/fuse or by a field, does to the whole
// `record` that `given`, its argument `index`, points to; empty for nothing
// that matters.
std::string_view Forms::DoneTo(const Expr *absl_nonnull given,
                               const clang::RecordDecl &record,
                               const CallExpr &call, unsigned index) const {
  const FunctionDecl *callee = call.getDirectCallee();
  std::string_view name = callee == nullptr ? "" : NameOf(callee);
  if (IsMemsetName(name) && ConstantOf(call.getArg(1), context_) == 0) {
    const Expr *own = AddressedBy(given);
    return own != nullptr && NamedVariable(own) != nullptr ? "" : kClears;
  }
  if (IsMemsetName(name) || IsByteCopyName(name)) {
    return kBytes;
  }
  if (absl::c_linear_search(kEnds, name) ||
      absl::c_linear_search(kNotRun, name) ||
      absl::c_linear_search(kKeepers,
                            absl::StrCat(NameOfRecord(record), " in ", name)) ||
      (index == 0 && absl::c_linear_search(kToServer, name)) ||
      (absl::c_linear_search(kMovers, name) &&
       absl::c_all_of(record.fields(), IsUnasked)) ||
      // said.cc reads which message is copied in.
      (absl::StrContains(name, "from_user") &&
       fuse_.FileOf(&record) == kMessages)) {
    return "";
  }
  return HandsOut(call, index) ? "hands out a struct as a `void *`" : "";
}

void Forms::CheckArguments(const CallExpr &call) {
  for (unsigned i = 0; i < call.getNumArgs(); ++i) {
    if (!call.getArg(i)->getType()->isPointerType()) {
      continue;
    }
    for (const Expr *pointer : PointersIn(call.getArg(i))) {
      const clang::RecordDecl *record =
          Asked(pointer->getType()->getPointeeType());
      std::string_view does =
          record == nullptr ? "" : DoneTo(pointer, *record, call, i);
      if (!does.empty()) {
        RefuseWhole(call, *record, does);
      }
    }
  }
}

void Forms::CheckCall(const CallExpr &call) {
  if (Asked(call.getType()) != nullptr) {
    Refuse(call, "gives a struct at once");
  }
  const FunctionDecl *callee = call.getDirectCallee();
  if (callee == nullptr || fuse_.Ours(callee) == nullptr) {
    CheckArguments(call);
  }
  if (callee != nullptr) {
    return;
  }
  const Expr *by = call.getCallee()->IgnoreParenCasts();
  while (const auto *e = llvm::dyn_cast<clang::UnaryOperator>(by)) {
    by = e->getSubExpr()->IgnoreParenCasts();
  }
  const MemberExpr *m = MemberOf(by);
  const clang::VarDecl *in = m == nullptr ? nullptr : VariableAround(m);
  // A tracepoint runs who is hooked to it.
  if (!IsOfHeader(call.getCallee()->getExprLoc(), context_) &&
      (m == nullptr || (in != nullptr && in->hasLocalStorage()))) {
    Refuse(call,
           "is a call by a pointer that is in no field, or in a variable");
  } else if (m != nullptr) {
    CheckGiven(call, *m);
  }
}

void Forms::CheckGiven(const CallExpr &call, const MemberExpr &by) {
  std::string field = NameOfField(FieldOf(&by));
  if (given_.contains(field) && !absl::c_linear_search(kFollowed, field)) {
    Refuse(call,
           absl::StrCat("is a call of what a function stored in ", field));
  }
}

void Forms::CheckWhole(const Expr &e, const clang::RecordDecl &record) {
  const auto *list = llvm::dyn_cast<InitListExpr>(&e);
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(&e);
  const auto *made = assign == nullptr
                         ? nullptr
                         : llvm::dyn_cast<clang::CompoundLiteralExpr>(
                               SeenThrough(assign->getRHS()));
  const auto *cast = llvm::dyn_cast<clang::CastExpr>(&e);
  if (list != nullptr && !IsZero(list, context_) && !IsStart(*list, record)) {
    RefuseWhole(e, record, kFills);
  } else if (made != nullptr && IsZero(made->getInitializer(), context_)) {
    RefuseWhole(e, record, kClears);
  } else if (cast != nullptr && !llvm::isa<clang::CompoundLiteralExpr>(
                                    cast->getSubExpr()->IgnoreParens())) {
    RefuseWhole(e, record, kCopies);
  }
}

void Forms::CheckCleanups(const clang::DeclStmt &declares) {
  bool is_asked = absl::c_any_of(
      declares.decls(), [&](const clang::Decl *absl_nonnull one) {
        const auto *var = llvm::dyn_cast<clang::VarDecl>(one);
        return var != nullptr &&
               (Asked(var->getType()) != nullptr ||
                (var->getType()->isPointerType() &&
                 Asked(var->getType()->getPointeeType()) != nullptr));
      });
  for (const FunctionDecl *cleanup : CleanupsOf(declares)) {
    if (is_asked && !absl::c_linear_search(kCleanups, NameOf(cleanup))) {
      Refuse(declares, absl::StrCat("runs ", NameOf(cleanup),
                                    " on a struct, and no call says so"));
    }
  }
}

// Whether `operand`, of assembly, is a whole struct that a pass may ask for a
// field of, an array in one, or what is where a pointer to one leads, or is
// such a pointer.
bool Forms::IsGivenWhole(const Expr *absl_nonnull operand) const {
  const Expr *at = SeenThrough(operand);
  const MemberExpr *m = MemberOf(at);
  const auto *through = llvm::dyn_cast<clang::UnaryOperator>(at);
  bool is_through =
      through != nullptr && through->getOpcode() == clang::UO_Deref;
  return Asked(at->getType()) != nullptr ||
         (m != nullptr && at->getType()->isArrayType() &&
          IsAsked(FieldOf(m))) ||
         absl::c_any_of(PointersIn(is_through ? through->getSubExpr() : at),
                        [&](const Expr *absl_nonnull pointer) {
                          return Asked(pointer->getType()->getPointeeType()) !=
                                 nullptr;
                        });
}

void Forms::CheckAssembly(const clang::AsmStmt &assembly) {
  if (IsOfHeader(assembly.getBeginLoc(), context_) &&
      absl::c_linear_search(kOfPointers, MacroThatHas(assembly, context_))) {
    return;
  }
  for (const Stmt *absl_nonnull operand : assembly.children()) {
    const auto *e = llvm::cast<Expr>(operand);
    if (IsGivenWhole(e)) {
      Refuse(*e, "is given to assembly, which may store anywhere in it");
    }
  }
}

void Forms::Check(const Stmt *absl_nonnull s) {
  // What is in a type, as in typeof, is not run.
  if (s != body_ && !parents_.hasParent(s)) {
    return;
  }
  if (const auto *call = llvm::dyn_cast<CallExpr>(s)) {
    CheckCall(*call);
  } else if (const auto *m = llvm::dyn_cast<MemberExpr>(s)) {
    CheckField(*m);
  } else if (const auto *declares = llvm::dyn_cast<clang::DeclStmt>(s)) {
    CheckCleanups(*declares);
  } else if (const auto *assembly = llvm::dyn_cast<clang::AsmStmt>(s)) {
    CheckAssembly(*assembly);
  } else if (const auto *whole = llvm::dyn_cast<Expr>(s); whole != nullptr) {
    if (const clang::RecordDecl *record = Asked(whole->getType())) {
      CheckWhole(*whole, *record);
    }
  }
}

}  // namespace

std::span<const std::string_view> FieldsStoredUnseen() { return kAddressed; }
std::span<const std::string_view> FieldsOfBits() { return kBits; }
std::span<const std::string_view> FieldsUnasked() { return kUnasked; }
std::span<const std::string_view> FieldsNamed() { return kNamed; }
std::span<const std::string_view> FieldsAsked() { return kAskedFields; }
std::vector<std::string_view> WholesUnread() {
  std::vector<std::string_view> wheres;
  absl::c_transform(kUnread, std::back_inserter(wheres),
                    [](const Done &one) { return one.where; });
  return wheres;
}

std::vector<std::string> UnseenForms(std::string_view kernel,
                                     std::span<clang::ASTContext *const> units,
                                     std::string_view root) {
  FuseProgram fuse(units, root);
  absl::btree_set<std::string> rows;
  auto add = [&](std::string_view where, const Forms &forms) {
    for (const std::string &why : forms.found()) {
      rows.insert(absl::StrCat(
          kernel, " ", where, " not derived: what it stores and calls: ", why));
    }
  };
  absl::btree_set<std::string> given;
  for (const auto &f : fuse.functions()) {
    for (const Stmt *s : f->stmts) {
      absl::c_move(GivenFunctions(s), std::inserter(given, given.end()));
    }
  }
  for (const auto &f : fuse.functions()) {
    Forms forms(fuse, given, *f->decl, f->decl->getBody());
    absl::c_for_each(f->stmts,
                     [&](const Stmt *absl_nonnull s) { forms.Check(s); });
    add(f->where, forms);
  }
  for (const clang::VarDecl *absl_nonnull var : fuse.variables()) {
    std::string file = fuse.FileOf(var);
    const Expr *init = var->getInit();
    if (init == nullptr || !absl::StartsWith(file, kFuse)) {
      continue;
    }
    Statements statements;
    statements.TraverseStmt(init);
    Forms forms(fuse, given, *var, init);
    absl::c_for_each(statements.all,
                     [&](const Stmt *absl_nonnull s) { forms.Check(s); });
    add(absl::StrCat(file, ":", std::string_view(var->getName())), forms);
  }
  return {rows.begin(), rows.end()};
}

}  // namespace dcfs

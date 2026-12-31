// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Whether an inotify watch keeps a FUSE inode in the kernel's cache after
// the name is gone, so that FUSE_NOTIFY_RETRIEVE of that node still works
// and a plain umount is not EBUSY: the facts a reserved file of the ring
// server would rest on (DESIGN.md, a regular file of the server's own for
// the no-ops). The server is fusewire/testonly/raw_fuse.h; no dcfs. Read at
// Linux v6.12, v6.18 and v7.3, and run on each.
//
// No proof: a fact of the kernel is outside our code. None tried.
// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <linux/fuse.h>
#include <sys/inotify.h>
#include <sys/stat.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/files.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/testonly/raw_fuse.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;

// The reserved name, answered as kFile, and an unwatched name whose FORGET
// orders a drop of the inode caches.
constexpr std::string_view kPin = "pin";
constexpr std::string_view kOther = "g";
// The kernel finds the reply's request by this number. Its own are even
// (fs/fuse/dev.c:fuse_get_unique_locked).
constexpr uint64_t kNotifyUnique = uint64_t{1} << 62;

// Drops the dentries and inodes nothing holds (proc_sys_vm(5)). The guest
// is a virtual machine.
absl::Status DropDentriesAndInodes() {
  return WriteStringToFile("/proc/sys/vm/drop_caches", "2");
}

absl::StatusOr<off_t> SizeOf(const std::string &path) {
  ASSIGN_OR_RETURN(struct stat st, BackingFstatat(DirFd::kCwd, path));
  return st.st_size;
}

// How many FORGETs of `node` came from the `from`th message on.
size_t ForgetsOf(const RawFuse &fuse, uint64_t node, size_t from) {
  size_t count = 0;
  std::vector<DecodedRequest> all = fuse.Decoded(from);
  for (const auto &[header, forget] : FindAll<ForgetRequest>(all)) {
    count += header.nodeid == node ? 1 : 0;
  }
  for (const auto &[header, batch] : FindAll<BatchForgetRequest>(all)) {
    for (const ForgetOne &one : batch.forgets) {
      count += one.nodeid == node ? 1 : 0;
    }
  }
  return count;
}

size_t OpcodesOf(const RawFuse &fuse, uint32_t opcode, size_t from) {
  size_t count = 0;
  for (const DecodedRequest &request : fuse.Decoded(from)) {
    count += request.header.opcode == opcode ? 1 : 0;
  }
  return count;
}

// FUSE_NOTIFY_RETRIEVE of no bytes of `node`: the write's status. The
// kernel looks the node up in its inode cache (fs/fuse/dev.c or
// fs/fuse/notify.c:fuse_notify_retrieve).
absl::Status Retrieve(const RawFuse &fuse, uint64_t node) {
  fuse_notify_retrieve_out retrieve = {.notify_unique = kNotifyUnique,
                                       .nodeid = node,
                                       .offset = 0,
                                       .size = 0,
                                       .padding = 0};
  fuse_out_header header = {.len = sizeof(header) + sizeof(retrieve),
                            .error = FUSE_NOTIFY_RETRIEVE,
                            .unique = 0};
  std::array<iovec, 2> parts = {
      iovec{.iov_base = &header, .iov_len = sizeof(header)},
      iovec{.iov_base = &retrieve, .iov_len = sizeof(retrieve)}};
  return BackingWritev(fuse.device(), parts.data(),
                       static_cast<int>(parts.size()))
      .status();
}

// Answers every LOOKUP from now on with ENOENT. A timeout of 0 makes the
// kernel look the name up twice: once to revalidate, once to walk it
// (fs/fuse/dir.c:fuse_dentry_revalidate). OnNext is one request, so each
// answer arms the next.
void HideLookups(RawFuse &fuse) {
  fuse.OnNext(FUSE_LOOKUP, [&fuse](const RequestHeader &header) {
    fuse.Fail(header.unique, ReplyError::Of<ENOENT>());
    HideLookups(fuse);
    return true;
  });
}

// Looks `kPin` up, optionally watches it, then answers that name with
// ENOENT. `watch` is kept until the caller lets it go. The mount has
// entries_expire, so each LOOKUP of a name has entry_valid 0.
absl::Status LookUpAndHide(RawFuse &fuse,
                           FileDescriptor *absl_nullable watch) {
  fuse.ReuseNode(kFile, /*generation=*/1, std::string(kPin));
  RETURN_IF_ERROR(fuse.Serve([&] { return SizeOf(fuse.In(kPin)); }).status());
  RETURN_IF_ERROR(fuse.Serve([&] { return SizeOf(fuse.In(kOther)); }).status());
  if (watch != nullptr) {
    ASSIGN_OR_RETURN(*watch, fuse.Serve([&]() -> absl::StatusOr<FileDescriptor> {
      ASSIGN_OR_RETURN(FileDescriptor notify, syscalls::inotify_init1(0));
      RETURN_IF_ERROR(
          syscalls::inotify_add_watch(notify, fuse.In(kPin), IN_DELETE_SELF)
              .status());
      return notify;
    }));
  }
  HideLookups(fuse);
  absl::Status hidden =
      fuse.Serve([&] { return SizeOf(fuse.In(kPin)).status(); });
  if (StatusToErrno(hidden) != ENOENT) {
    return hidden.ok() ? InternalErrorBuilder() << "the hidden name was found"
                       : hidden;
  }
  return absl::OkStatus();
}

// A watch on a looked-up regular file keeps the inode after the name is
// answered ENOENT and the inode caches are dropped: no FORGET of that node
// comes, FUSE_NOTIFY_RETRIEVE of size 0 succeeds and its FUSE_NOTIFY_REPLY
// comes, and a plain umount2 is not EBUSY. The FORGET of an unwatched node
// from the same drop is the event that the drop has been read.
TEST(FuseWatchFactsTest, AWatchKeepsTheNodeAndDoesNotBusyTheMount) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<RawFuse> fuse,
                       RawFuse::Mount("watch_keeps", {.entries_expire = true}));
  FileDescriptor watch;
  ASSERT_THAT(LookUpAndHide(*fuse, &watch), IsOk());

  size_t before_drop = fuse->LogSize();
  ASSERT_THAT(fuse->Serve([] { return DropDentriesAndInodes(); },
                          /*read_after=*/true),
              IsOk());
  EXPECT_GE(ForgetsOf(*fuse, kOtherFile, before_drop), 1u);
  EXPECT_EQ(ForgetsOf(*fuse, kFile, 0), 0u);

  size_t before_retrieve = fuse->LogSize();
  ASSERT_THAT(fuse->Serve([&] { return Retrieve(*fuse, kFile); }), IsOk());
  EXPECT_GE(OpcodesOf(*fuse, FUSE_NOTIFY_REPLY, before_retrieve), 1u);

  ASSERT_THAT(fuse->Unmount(), IsOk());
  EXPECT_EQ(fuse->Next(), std::nullopt);
}

// The same without the watch: the node is forgotten, and
// FUSE_NOTIFY_RETRIEVE of it is ENOENT. This is the control that the test
// can fail. The FORGET may come as soon as the name is answered ENOENT,
// when nothing holds the inode, or from the drop; either is the kernel
// letting the node go.
TEST(FuseWatchFactsTest, WithoutTheWatchTheNodeIsForgotten) {
  ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<RawFuse> fuse,
      RawFuse::Mount("watch_control", {.entries_expire = true}));
  ASSERT_THAT(LookUpAndHide(*fuse, nullptr), IsOk());

  size_t before_drop = fuse->LogSize();
  ASSERT_THAT(fuse->Serve([] { return DropDentriesAndInodes(); },
                          /*read_after=*/true),
              IsOk());
  EXPECT_GE(ForgetsOf(*fuse, kOtherFile, before_drop), 1u);
  EXPECT_GE(ForgetsOf(*fuse, kFile, 0), 1u);

  absl::Status retrieved = fuse->Serve([&] { return Retrieve(*fuse, kFile); });
  EXPECT_EQ(StatusToErrno(retrieved), ENOENT) << retrieved;
}

}  // namespace
}  // namespace dcfs

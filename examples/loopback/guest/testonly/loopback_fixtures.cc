// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The bodies of the fixtures of the loopback tests, which loopback_fixtures.h
// declares.

#include "examples/loopback/guest/testonly/loopback_fixtures.h"

#include <fcntl.h>
#include <sys/stat.h>

#include <memory>
#include <string>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/whole_file.h"
#include "fusewire/kernel_ring.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "test/qemu/guest/daemon_mount.h"
#include "test/qemu/guest/guest.h"

namespace loopback {

LoopbackTest::~LoopbackTest() = default;

void LoopbackTest::SetUp() {
  // The daemon takes a machine whose administrator turned the ring on.
  ASSERT_THAT(bedrock::WriteStringToFile(fusewire::kKernelRingSwitch, "1"),
              IsOk());
  source_ = absl::StrCat(dcfs::TestTmp(), "/", TestName(), ".source");
  mount_ = absl::StrCat(dcfs::TestTmp(), "/", TestName(), ".mount");
  ASSERT_THAT(dcfs::Mkdir(source_), IsOk());
  ASSERT_THAT(dcfs::Mkdir(mount_), IsOk());
  ASSERT_OK_AND_ASSIGN(daemon_, Start());
}

// The daemon must have served to the end and end well.
void LoopbackTest::TearDown() {
  if (daemon_ != nullptr) EXPECT_THAT(daemon_->Unmount(), IsOk());
}

absl::StatusOr<std::unique_ptr<DaemonMount> absl_nonnull>
LoopbackTest::Start() const {
  return DaemonMount::Start({.program = "/test/data/loopback",
                             .argv = {"loopback", source_, mount_},
                             .type = "fuse.loopback",
                             .mountpoint = mount_});
}

void LoopbackTest::Restart() {
  ASSERT_THAT(daemon_->Unmount(), IsOk());
  ASSERT_OK_AND_ASSIGN(daemon_, Start());
}

std::string LoopbackTest::TestName() {
  // The name of a TEST_P's case has a slash, which would be a directory.
  return absl::StrReplaceAll(
      testing::UnitTest::GetInstance()->current_test_info()->name(),
      {{"/", "_"}});
}

LoopbackSetidTest::~LoopbackSetidTest() = default;

absl::StatusOr<mode_t> LoopbackSetidTest::ModeAfter(
    const dcfs::Identity &who,
    absl::FunctionRef<absl::Status(const FileDescriptor &file)> change) {
  RETURN_IF_ERROR(WriteFile(Source("file"), "program"));
  ASSIGN_OR_RETURN(FileDescriptor file,
                   syscalls::open(Mount("file"), O_WRONLY));
  RETURN_IF_ERROR(syscalls::chmod(Source("file"), kSetids));
  auto as_who = [&]() -> absl::StatusOr<std::string> {
    RETURN_IF_ERROR(change(file));
    return std::string();
  };
  RETURN_IF_ERROR(dcfs::InChild(as_who, who).status());
  ASSIGN_OR_RETURN(struct stat st, syscalls::stat(Source("file")));
  return st.st_mode & ALLPERMS;
}

}  // namespace loopback

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The fixtures of the loopback tests. Each program's test binary is built from
// loopback_test.cc, from the file of the cases of that program alone, and from
// loopback_fixtures.cc, which has the bodies of these fixtures.
#ifndef EXAMPLES_LOOPBACK_GUEST_LOOPBACK_FIXTURES_H_
#define EXAMPLES_LOOPBACK_GUEST_LOOPBACK_FIXTURES_H_

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <sys/stat.h>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/files.h"
#include "gtest/gtest.h"
#include "test/qemu/guest/daemon_mount.h"
#include "test/qemu/guest/guest.h"

namespace loopback {
namespace syscalls = ::bedrock::syscalls;
using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::bedrock::FileDescriptor;
using ::dcfs::DaemonMount;
using ::dcfs::ReadFileToString;
using ::dcfs::WriteFile;

class LoopbackTest : public testing::Test {
 public:
  LoopbackTest() = default;
  ~LoopbackTest() override;
  LoopbackTest(const LoopbackTest &) = delete;
  LoopbackTest &operator=(const LoopbackTest &) = delete;
  LoopbackTest(LoopbackTest &&) = delete;
  LoopbackTest &operator=(LoopbackTest &&) = delete;

 protected:
  void SetUp() override;
  void TearDown() override;

  std::string Source(std::string_view name) const {
    return absl::StrCat(source_, "/", name);
  }
  std::string Mount(std::string_view name) const {
    return absl::StrCat(mount_, "/", name);
  }
  absl::StatusOr<std::unique_ptr<DaemonMount> absl_nonnull> Start() const;

  // A new daemon on a new mount: neither it nor the kernel knows a file.
  void Restart();

  // The daemon, for a test that ends it itself.
  std::unique_ptr<DaemonMount> absl_nullable TakeDaemon() {
    return std::move(daemon_);
  }

 private:
  static std::string TestName();

  std::string source_;
  std::string mount_;
  std::unique_ptr<DaemonMount> absl_nullable daemon_;
};

// A change of the contents takes setuid and setgid from a file, unless root
// makes it. The kernel leaves that to the server, and has not seen the bits
// here: they are set in the source once the file is open. No proof is possible:
// it is about what the kernel asks for.
class LoopbackSetidTest : public LoopbackTest {
 public:
  LoopbackSetidTest() = default;
  ~LoopbackSetidTest() override;
  LoopbackSetidTest(const LoopbackSetidTest &) = delete;
  LoopbackSetidTest &operator=(const LoopbackSetidTest &) = delete;
  LoopbackSetidTest(LoopbackSetidTest &&) = delete;
  LoopbackSetidTest &operator=(LoopbackSetidTest &&) = delete;

 protected:
  static constexpr mode_t kWithoutSetids = 0777;
  static constexpr mode_t kSetids = S_ISUID | S_ISGID | kWithoutSetids;
  static dcfs::Identity Alice() {
    return {.uid = dcfs::kAliceUid, .gid = dcfs::kAliceGid, .groups = {}};
  }
  static dcfs::Identity Root() { return {.uid = 0, .gid = 0, .groups = {}}; }

  // The mode of a file with both after `change` by `who`.
  absl::StatusOr<mode_t> ModeAfter(
      const dcfs::Identity &who,
      absl::FunctionRef<absl::Status(const FileDescriptor &file)> change);
};

}  // namespace loopback

#endif  // EXAMPLES_LOOPBACK_GUEST_LOOPBACK_FIXTURES_H_

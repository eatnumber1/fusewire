// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a FileSystemServer answers without a word to its file system:
// crux-llvm proves it for every such request, and gtest runs it on some.
#include <linux/fuse.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "fusewire/file_system.h"
#include "fusewire/file_system_server.h"
#include "fusewire/fuse_wire.h"
#include "gtest/gtest.h"
#include "proofs/after_enosys.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace fusewire {
namespace {

using ::bedrock::Any32;
using ::bedrock::Any64;
using ::bedrock::Either;

// No coroutine here waits.
class NoIo final : public co::Io {
 public:
  std::optional<int> Submit(co::Operation &) override { __builtin_trap(); }
  void Cancel(co::Operation &) override { __builtin_trap(); }
  co::Inbox &inbox() override { __builtin_trap(); }
};

// A file system that does not want FUSE_POLL.
struct WithoutPoll {
  struct Node {};
  struct OpenFile {};

  // Nothing here is asked.
  static co::Co<absl::StatusOr<Entry<Node>>> Lookup(
      const Header &, Node &, const dcfs::LookupRequest &) {
    co_return Unasked();
  }
  static co::Co<absl::StatusOr<AttrReply>> Getattr(
      const Header &, Node &, OpenFile *absl_nullable,
      const dcfs::GetattrRequest &) {
    co_return Unasked();
  }
  static absl::Status Unasked() { __builtin_trap(); }
};

// Each kernel asks no more after that answer (after_enosys.h, from the table).
PROVED_TEST(FileSystemProof, WithoutPollTheAnswerIsThatNobodyServesIt) {
  NoIo io;
  WithoutPoll file_system;
  // No request here is of the root.
  WithoutPoll::Node root;
  FileSystemServer server(file_system, root);
  dcfs::PollRequest poll = {.fh = Any64("fh"),
                            .kernel_handle = Any64("kernel_handle"),
                            .events = Any32("events"),
                            .waits = Either("waits")};
  dcfs::DecodedRequest decoded = {.header = {}, .body = poll};
  std::array<char, dcfs::kFusePollOutSize> reply = {};
  co::Request<absl::StatusOr<size_t>> request(io,
                                              server.Answer(decoded, reply));
  request.Start();
  const std::optional<absl::StatusOr<size_t>> &answer = request.result();
  EXPECT_TRUE(answer.has_value());
  if (!answer.has_value()) return;
  absl::StatusOr<int> error = bedrock::GetErrnoFromStatus(answer->status());
  EXPECT_TRUE(error.ok());
  EXPECT_EQ(*error, ENOSYS);
  EXPECT_TRUE(dcfs::IsStoppedAtEnosysByEveryKernel(FUSE_POLL));
  SOMETIMES(poll.waits);
}

}  // namespace
}  // namespace fusewire

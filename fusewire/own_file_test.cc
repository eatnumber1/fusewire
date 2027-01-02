// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// IsOurs and the answers of OwnFile, and Make on a file that is not ours,
// without a mount. Start and Make on a mount take a server that answers:
// guest/ring_connection_test.cc.
//
// No proof: Answer is a coroutine, and the proofs have no stand-in for
// those. IsOurs is a few comparisons of a request; a proof of those was not
// tried, as OwnRequests beside this has none. None tried of known, which
// reads one flag.
#include "fusewire/own_file.h"

// S_IFREG: include-cleaner attributes it to this header, not <sys/stat.h>,
// once <fcntl.h> is in the translation unit (bedrock/syscalls.h includes it).
#include <fcntl.h>
#include <linux/fuse.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/ring_slot.h"
#include "fusewire/testonly/fake_queue.h"
#include "fusewire/testonly/serving_slot.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"

namespace fusewire {

class OwnFileTestPeer {
 public:
  static void SetName(OwnFile &file, std::string_view name) {
    // chosen: of the length that a name has, so that a longer or shorter one
    // is another.
    ASSERT_EQ(name.size(), file.name_.size() - 1);
    std::ranges::copy(name, file.name_.begin());
    file.named_ = true;
  }
};

namespace {

using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;

// chosen: any, for no process is told from another.
constexpr pid_t kProcess = 42;
constexpr uint64_t kUnique = 7;
constexpr size_t kPayloadSize = 8192;
constexpr std::string_view kName = "0123456789abcdef0123456789abcdef";
constexpr std::string_view kLonger = "0123456789abcdef0123456789abcdefg";
constexpr std::string_view kOtherName = "0123456789abcdef0123456789abcdee";
// chosen: readable, as a file that no program writes.
constexpr mode_t kPermissions = 0444;

// Answers each request as `file` does.
class AnswerServer final : public SlotServer {
 public:
  explicit AnswerServer(OwnFile &file) : file_(file) {}
  co::Co<absl::StatusOr<size_t>> Serve(SlotRequest &slot) override {
    co_return co_await file_.Answer(slot);
  }

 private:
  OwnFile &file_;
};

class OwnFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Any file: nothing reads it.
    std::string path = ::testing::TempDir() + "/device.XXXXXX";
    ASSERT_OK_AND_ASSIGN(device_, bedrock::syscalls::mkstemp(path));
    serving_.Start();
  }

  // Sends a request, whose reply is then in queue_.
  void Send(uint32_t opcode, uint64_t node) {
    queue_.Send(opcode, kUnique, "", kName, node);
  }
  int Error() const { return -queue_.reply_header().error; }

  bedrock::FileDescriptor device_;
  FakeQueue queue_;
  OwnFile file_;
  AnswerServer server_{file_};
  ServingSlot serving_{queue_, device_, /*queue=*/0, kPayloadSize, server_};
};

struct IsOursCase {
  std::string_view label;
  uint32_t opcode;
  uint64_t node;
  // What the request has, without the NUL.
  std::string_view asked;
  // The file's name, or empty while it has none.
  std::string_view name;
  bool ours;
};

class OwnFileIsOursTest : public OwnFileTest,
                          public ::testing::WithParamInterface<IsOursCase> {};

// No proof: a proof of these comparisons of a request was not tried.
// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(OwnFileIsOursTest, MatchesTheNameAndTheNode) {
  const IsOursCase &c = GetParam();
  if (!c.name.empty()) OwnFileTestPeer::SetName(file_, c.name);
  fuse_in_header request = {};
  request.opcode = c.opcode;
  request.nodeid = c.node;
  request.pid = kProcess;
  std::string payload(c.asked);
  payload.push_back('\0');
  EXPECT_THAT(file_.IsOurs(request, payload), Eq(c.ours)) << c.label;
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro code
INSTANTIATE_TEST_SUITE_P(
    Requests, OwnFileIsOursTest,
    ::testing::Values(IsOursCase{"lookup of the name", FUSE_LOOKUP,
                                 FUSE_ROOT_ID, kName, kName, true},
                      IsOursCase{"lookup of another name", FUSE_LOOKUP,
                                 FUSE_ROOT_ID, kOtherName, kName, false},
                      IsOursCase{"lookup of a longer name", FUSE_LOOKUP,
                                 FUSE_ROOT_ID, kLonger, kName, false},
                      IsOursCase{"lookup before there is a name", FUSE_LOOKUP,
                                 FUSE_ROOT_ID, kName, "", false},
                      IsOursCase{"lookup of the name elsewhere", FUSE_LOOKUP, 2,
                                 kName, kName, false},
                      IsOursCase{"unlink of the name", FUSE_UNLINK,
                                 FUSE_ROOT_ID, kName, kName, false},
                      IsOursCase{"getattr of the node", FUSE_GETATTR,
                                 OwnFile::kNode, "", kName, true},
                      IsOursCase{"getattr of the root", FUSE_GETATTR,
                                 FUSE_ROOT_ID, "", kName, false}),
    [](const ::testing::TestParamInfo<IsOursCase> &row) {
      std::string label(row.param.label);
      for (char &c : label) {
        if (c == ' ') c = '_';
      }
      return label;
    });

// The watch succeeds on a file for which nobody came to us.
// No proof: not tried; the kernel makes the watch, in another process.
TEST_F(OwnFileTest, AWatchWithoutOurAnswerLeavesNoFile) {
  EXPECT_FALSE(file_.known());
  std::string directory =
      ::testing::TempDir() + "/a-file-that-nobody-gave-usXXXXXX";
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor file,
                       bedrock::syscalls::mkstemp(directory));
  std::string_view name(directory);
  name.remove_prefix(directory.rfind('/') + 1);
  OwnFileTestPeer::SetName(file_, name);
  EXPECT_THAT(bedrock::GetErrnoFromStatus(file_.Make(::testing::TempDir())),
              IsOkAndHolds(EEXIST));
  EXPECT_FALSE(file_.known());
}

TEST_F(OwnFileTest, LookupGivesTheNodeAndDoesNotKeepTheName) {
  Send(FUSE_LOOKUP, FUSE_ROOT_ID);
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply().size(), Eq(sizeof(fuse_entry_out)));
  fuse_entry_out entry = bedrock::Load<fuse_entry_out>(queue_.reply());
  dcfs::WireTimeout valid = dcfs::ToWireTimeout(absl::InfiniteDuration());
  EXPECT_THAT(entry.nodeid, Eq(OwnFile::kNode));
  EXPECT_THAT(entry.generation, Eq(uint64_t{0}));
  EXPECT_THAT(entry.entry_valid, Eq(uint64_t{0}));
  EXPECT_THAT(entry.entry_valid_nsec, Eq(uint32_t{0}));
  EXPECT_THAT(entry.attr_valid, Eq(valid.seconds));
  EXPECT_THAT(entry.attr_valid_nsec, Eq(valid.nanoseconds));
  EXPECT_THAT(entry.attr.ino, Eq(OwnFile::kNode));
  EXPECT_THAT(entry.attr.mode,
              Eq(static_cast<uint32_t>(S_IFREG | kPermissions)));
  EXPECT_THAT(entry.attr.nlink, Eq(uint32_t{1}));
  EXPECT_THAT(entry.attr.size, Eq(uint64_t{0}));
}

TEST_F(OwnFileTest, GetattrOfTheNodeGivesTheSameAttributes) {
  Send(FUSE_GETATTR, OwnFile::kNode);
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply().size(), Eq(sizeof(fuse_attr_out)));
  fuse_attr_out attr = bedrock::Load<fuse_attr_out>(queue_.reply());
  dcfs::WireTimeout valid = dcfs::ToWireTimeout(absl::InfiniteDuration());
  EXPECT_THAT(attr.attr_valid, Eq(valid.seconds));
  EXPECT_THAT(attr.attr_valid_nsec, Eq(valid.nanoseconds));
  EXPECT_THAT(attr.attr.ino, Eq(OwnFile::kNode));
  EXPECT_THAT(attr.attr.mode,
              Eq(static_cast<uint32_t>(S_IFREG | kPermissions)));
  EXPECT_THAT(attr.attr.nlink, Eq(uint32_t{1}));
  EXPECT_THAT(attr.attr.size, Eq(uint64_t{0}));
}

TEST_F(OwnFileTest, AccessOfTheNodeSucceedsWithNoBytes) {
  Send(FUSE_ACCESS, OwnFile::kNode);
  EXPECT_THAT(Error(), Eq(0));
  EXPECT_THAT(queue_.reply().size(), Eq(size_t{0}));
}

TEST_F(OwnFileTest, AnotherOpcodeIsEio) {
  Send(FUSE_OPEN, OwnFile::kNode);
  EXPECT_THAT(Error(), Eq(EIO));
}

}  // namespace
}  // namespace fusewire

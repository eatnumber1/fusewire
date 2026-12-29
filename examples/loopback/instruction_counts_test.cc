// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How many system calls, and instructions, the example file system takes for a
// request once the server has given it one. The source is of no file system
// that it knows to answer from memory, so that the numbers are the same on
// every machine. No proof tried: it is callgrind that counts.
#include "bedrock/testonly/instruction_counts.h"

#include <fcntl.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/log/check.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/cpu_set.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/whole_file.h"
#include "examples/loopback/closer.h"
#include "examples/loopback/loopback.h"
#include "examples/loopback/source_nodes.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/transfer.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/ring.h"
#include "ringwork/testonly/fake_io.h"

namespace loopback {
namespace {

using ::absl_testing::IsOk;

constexpr uint64_t kTimes = 100;
constexpr size_t kPage = 4096;

// All that is counted runs in here.
template <typename Work>
ABSL_ATTRIBUTE_NOINLINE void Counted(const Work &work) {
  for (uint64_t i = 0; i < kTimes; ++i) work();
}

// The example on a directory with one file `a` of a page, and a ring. What it
// has the pool do is done at once.
class Example {
 public:
  Example(co::Ring &ring, SourceNodes &nodes, Closer &closer)
      : ring_(ring), nodes_(nodes), files_(nodes, closer, std::nullopt) {}

  template <typename T>
  using Request = co::Request<absl::StatusOr<T>>;

  Entry Lookup() {
    dcfs::LookupRequest name = {.name = "a"};
    Request<Entry> request(ring_, files_.Lookup(kHeader, nodes_.root(), name));
    return Finish(request);
  }
  void Getattr(SourceNode &node) {
    dcfs::GetattrRequest all = {};
    Request<fusewire::AttrReply> request(
        ring_, files_.Getattr(kHeader, node, nullptr, all));
    Finish(request);
  }
  Opened Open(SourceNode &node, uint32_t flags) {
    dcfs::OpenRequest how = {.flags = flags};
    Request<Opened> request(ring_, files_.Open(kHeader, node, how));
    return Finish(request);
  }
  void Read(SourceFile &file, std::span<char> page) {
    dcfs::ReadRequest what = {.size = static_cast<uint32_t>(page.size())};
    Request<size_t> request(
        ring_,
        Loopback::Read(kHeader, file, what, fusewire::ReadTransfer(page)));
    CHECK_EQ(Finish(request), page.size());
  }
  void Write(SourceFile &file, std::span<const char> page) {
    dcfs::WriteRequest what = {.data = page};
    Request<uint32_t> request(
        ring_,
        Loopback::Write(kHeader, file, what, fusewire::WriteTransfer(page)));
    CHECK_EQ(Finish(request), page.size());
  }

 private:
  static constexpr fusewire::Header kHeader = {};

  template <typename T>
  T Finish(Request<T> &request) {
    request.Start();
    std::optional<absl::StatusOr<T>> &result = request.result();
    while (!result.has_value()) CHECK_OK(ring_.RunOnce());
    CHECK_OK(*result);
    return **std::move(result);
  }

  co::Ring &ring_;
  SourceNodes &nodes_;
  Loopback files_;
};

void Count(std::string_view operation, Example &example) {
  // As the kernel would, this keeps the node, and the files that it opens.
  Entry entry = example.Lookup();
  SourceNode &node = *entry.node;
  Opened opened = example.Open(node, O_RDWR);
  std::vector<Opened> all;
  all.reserve(kTimes + 1);
  std::string page(kPage, 'x');
  auto count = [&](const auto &work) {
    // The first may make tables that the others use.
    work();
    bedrock::CountInstructions(operation, [&] { Counted(work); });
  };
  if (operation == "lookup") {
    count([&] { example.Lookup(); });
  } else if (operation == "getattr") {
    count([&] { example.Getattr(node); });
  } else if (operation == "open") {
    count([&] { all.push_back(example.Open(node, O_RDONLY)); });
  } else if (operation == "read") {
    count([&] { example.Read(*opened.file, page); });
  } else {
    CHECK_EQ(operation, "write");
    count([&] { example.Write(*opened.file, page); });
  }
}

TEST(InstructionCountsTest, EachRequestHasItsNumbers) {
  constexpr std::array<std::string_view, 5> kOperations = {
      "lookup", "getattr", "open", "read", "write"};
  constexpr std::array<std::string_view, 1> kTestOnly = {"co::FakeIo::"};
  bedrock::ExpectPinnedInstructions(
      {.names = kOperations,
       .code = {.loop_entry = "void loopback::(anonymous namespace)::Counted<",
                .test_only = kTestOnly,
                .trampolines = kTestOnly,
                .hooks = {}}},
      [](std::string_view operation) {
        ASSERT_THAT(
            bedrock::syscalls::sched_setaffinity(
                0, bedrock::CpuSetOf(bedrock::syscalls::sched_getcpu())),
            IsOk());
        std::string source = absl::StrCat(::testing::TempDir(), "/source");
        ASSERT_THAT(bedrock::MakeDirectory(source), IsOk());
        ASSERT_THAT(
            bedrock::WriteStringToFile(source + "/a", std::string(kPage, 'a')),
            IsOk());
        ASSERT_OK_AND_ASSIGN(
            bedrock::FileDescriptor directory,
            bedrock::syscalls::open(source, O_PATH | O_DIRECTORY));
        ASSERT_OK_AND_ASSIGN(absl_nonnull std::unique_ptr<Closer> closer,
                             Closer::Create());
        ASSERT_OK_AND_ASSIGN(
            absl_nonnull std::unique_ptr<SourceNodes> nodes,
            SourceNodes::Of(std::move(directory), std::nullopt, *closer));
        co::FakeIo pool;
        pool.FinishAtOnce();
        ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor wake,
                             bedrock::syscalls::eventfd(0));
        // chosen: more than there ever are at once.
        constexpr unsigned kEntries = 8;
        ASSERT_OK_AND_ASSIGN(auto ring,
                             co::Ring::Create(kEntries, pool, wake, [] {}));
        Example example(*ring, *nodes, *closer);
        Count(operation, example);
      });
}

}  // namespace
}  // namespace loopback

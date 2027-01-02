// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "bench/parallel_bench.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "bedrock/whole_file.h"
#include "fusewire/kernel_ring.h"
#include "test/qemu/guest/guest.h"

namespace {

using ::absl_testing::IsOk;
using ::parallel_bench::AddEntry;
using ::parallel_bench::Store;

// Counts what reaches the empty store.
class Counting final : public Store {
 public:
  explicit Counting(const parallel_bench::Tree &tree)
      : store_(parallel_bench::MakeEmptyStore(tree)) {}

  absl::StatusOr<absl_nonnull std::unique_ptr<Reader>> MakeReader() override {
    return store_->MakeReader();
  }
  absl::Status GetAttr(Reader &reader, uint64_t node,
                       struct stat &attr) override {
    ++getattrs;
    return store_->GetAttr(reader, node, attr);
  }
  absl::StatusOr<uint64_t> Lookup(Reader &reader, uint64_t parent,
                                  std::string_view name,
                                  struct stat &attr) override {
    ++lookups;
    return store_->Lookup(reader, parent, name, attr);
  }
  absl::StatusOr<std::string> ReadLink(Reader &reader, uint64_t node) override {
    ++readlinks;
    return store_->ReadLink(reader, node);
  }
  absl::Status List(Reader &reader, uint64_t directory, uint64_t offset,
                    AddEntry add) override {
    return store_->List(
        reader, directory, offset,
        [&](std::string_view name, uint64_t node, mode_t mode, uint64_t next) {
          bool added = add(name, node, mode, next);
          if (added) ++listed;
          return added;
        });
  }
  absl::StatusOr<uint64_t> Make(uint64_t parent, std::string_view name,
                                struct stat &attr) override {
    ++made;
    return store_->Make(parent, name, attr);
  }
  absl::Status Sync(uint64_t directory) override {
    ++synced;
    return store_->Sync(directory);
  }

  std::atomic<size_t> getattrs = 0;
  std::atomic<size_t> lookups = 0;
  std::atomic<size_t> readlinks = 0;
  std::atomic<size_t> listed = 0;
  std::atomic<size_t> made = 0;
  std::atomic<size_t> synced = 0;

 private:
  const absl_nonnull std::unique_ptr<Store> store_;
};

// So that the time of a request is not the kernel's alone.
// No proof tried: it is about what the kernel sends.
TEST(ParallelBenchTest, EveryRequestReachesTheStore) {
  ASSERT_THAT(bedrock::WriteStringToFile(fusewire::kKernelRingSwitch, "1"),
              IsOk());
  // Few, so that it is fast.
  constexpr size_t kNodes = 100;
  // More than one reply has room for.
  constexpr size_t kListed = 300;
  parallel_bench::Options options = {.mountpoint = dcfs::TestTmp(),
                                     .tree = {.programs = 2,
                                              .files = kNodes,
                                              .links = kNodes,
                                              .listed = kListed},
                                     .cpus = {1, 2},
                                     .rounds = 1,
                                     .length = absl::Milliseconds(1)};
  Counting store(options.tree);
  ASSERT_THAT(
      parallel_bench::Measure({{.name = "counts", .store = store}}, options),
      IsOk());
  // Each program asks for all once before it is measured: one and then two,
  // each alone and beside the writer.
  constexpr size_t kPrograms = 6;
  EXPECT_GE(store.getattrs, kPrograms * kNodes);
  // And those of the bursts, 32 on one CPU and then on two.
  constexpr size_t kBurstPrograms = 64;
  EXPECT_GE(store.lookups, (kPrograms + kBurstPrograms) * kNodes);
  EXPECT_GE(store.readlinks, kPrograms * kNodes);
  EXPECT_GE(store.listed, kPrograms * kListed);
  // With a writer 4 kinds are measured, on one CPU and on two.
  constexpr size_t kWithWriter = 8;
  EXPECT_GE(store.made, kWithWriter);
  EXPECT_EQ(store.synced, store.made);
}

}  // namespace

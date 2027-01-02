// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the kernel, fusewire and the programs cost by themselves: Measure
// (parallel_bench.h) with a store that has nothing in it.
//
//   parallel_bench_empty MOUNTPOINT CPUS THREADS_OF_CPU ROUNDS MILLISECONDS
//
// CPUS is a list, such as 1,2,4. It runs as root on a machine with
// /sys/module/fuse/parameters/enable_uring on.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "absl/time/time.h"
#include "bedrock/init.h"
#include "bench/parallel_bench.h"

namespace {

// How many there are, as above.
constexpr size_t kArguments = 5;

// False if `arguments` are not as above.
bool Parse(const std::array<std::string, kArguments> &arguments,
           parallel_bench::Options &options) {
  const auto &[mountpoint, cpus, threads, rounds, length] = arguments;
  options.mountpoint = mountpoint;
  options.cpus.clear();
  for (std::string_view each : absl::StrSplit(cpus, ',')) {
    size_t &count = options.cpus.emplace_back();
    if (!absl::SimpleAtoi(each, &count) || count == 0) return false;
  }
  int64_t milliseconds = 0;
  if (!absl::SimpleAtoi(threads, &options.threads_of_cpu) ||
      !absl::SimpleAtoi(rounds, &options.rounds) ||
      !absl::SimpleAtoi(length, &milliseconds)) {
    return false;
  }
  options.length = absl::Milliseconds(milliseconds);
  return options.threads_of_cpu > 0 && options.rounds > 0;
}

}  // namespace

int main(int argc, char *argv[]) {
  std::span<char *> given = bedrock::Init(argc, argv);
  std::array<std::string, kArguments> arguments;
  bool all = given.size() == arguments.size() + 1;
  if (all) std::ranges::copy(given.subspan(1), arguments.begin());
  parallel_bench::Options options;
  if (!all || !Parse(arguments, options)) {
    absl::FPrintF(stderr,
                  "usage: parallel_bench_empty MOUNTPOINT CPUS THREADS_OF_CPU "
                  "ROUNDS MILLISECONDS\n");
    return EXIT_FAILURE;
  }
  absl_nonnull std::unique_ptr<parallel_bench::Store> empty =
      parallel_bench::MakeEmptyStore(options.tree);
  absl::Status measured =
      parallel_bench::Measure({{.name = "empty", .store = *empty}}, options);
  if (!measured.ok()) {
    absl::FPrintF(stderr, "parallel_bench_empty: %v\n", measured);
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}

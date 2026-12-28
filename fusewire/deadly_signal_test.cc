// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/deadly_signal.h"

// The SIG* names: include-cleaner looks for them in <signal.h>, not
// <csignal>.
// NOLINTNEXTLINE(modernize-deprecated-headers): the names' header.
#include <signal.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::Not;

// The signals of a thread, as its status shows them.
struct Signals {
  uint64_t pending = 0;
  uint64_t shared = 0;
  uint64_t blocked = 0;
  uint64_t ignored = 0;
  uint64_t caught = 0;
  int tracer = 0;
};

std::string StatusOf(const Signals &signals) {
  return absl::StrCat(
      "Name:\tsh\nTracerPid:\t", signals.tracer,  //
      "\nSigPnd:\t", absl::Hex(signals.pending, absl::kZeroPad16),
      "\nShdPnd:\t", absl::Hex(signals.shared, absl::kZeroPad16), "\nSigBlk:\t",
      absl::Hex(signals.blocked, absl::kZeroPad16), "\nSigIgn:\t",
      absl::Hex(signals.ignored, absl::kZeroPad16), "\nSigCgt:\t",
      absl::Hex(signals.caught, absl::kZeroPad16), "\n");
}

absl::StatusOr<bool> IsDeadly(const Signals &signals) {
  return ShowsADeadlySignal(StatusOf(signals));
}

constexpr uint64_t SetOf(int signal) { return uint64_t{1} << (signal - 1); }

TEST(DeadlySignalTest, IsToldFromTheOthers) {
  constexpr uint64_t kTerm = SetOf(SIGTERM);
  constexpr uint64_t kKill = SetOf(SIGKILL);
  constexpr int kTracer = 7;
  EXPECT_THAT(IsDeadly({}), IsOkAndHolds(false));
  for (int signal : {SIGINT, SIGTERM, SIGQUIT, SIGKILL, SIGRTMAX}) {
    SCOPED_TRACE(signal);
    EXPECT_THAT(IsDeadly({.pending = SetOf(signal)}), IsOkAndHolds(true));
    EXPECT_THAT(IsDeadly({.shared = SetOf(signal)}), IsOkAndHolds(true));
  }
  for (int signal : {SIGCHLD, SIGCONT, SIGURG, SIGWINCH, SIGSTOP, SIGTSTP,
                     SIGTTIN, SIGTTOU}) {
    SCOPED_TRACE(signal);
    EXPECT_THAT(IsDeadly({.shared = SetOf(signal)}), IsOkAndHolds(false));
  }
  EXPECT_THAT(IsDeadly({.shared = kTerm, .blocked = kTerm}),
              IsOkAndHolds(false));
  EXPECT_THAT(IsDeadly({.shared = kTerm, .ignored = kTerm}),
              IsOkAndHolds(false));
  EXPECT_THAT(IsDeadly({.shared = kTerm, .caught = kTerm}),
              IsOkAndHolds(false));
  EXPECT_THAT(IsDeadly({.shared = kTerm, .tracer = kTracer}),
              IsOkAndHolds(false));
  EXPECT_THAT(IsDeadly({.pending = kKill, .tracer = kTracer}),
              IsOkAndHolds(true));
}

TEST(DeadlySignalTest, AStatusWithoutOneOfItsLinesIsRefused) {
  std::string whole = StatusOf({});
  ASSERT_THAT(ShowsADeadlySignal(whole), IsOkAndHolds(false));
  for (std::string_view name :
       {"SigPnd", "ShdPnd", "SigBlk", "SigIgn", "SigCgt", "TracerPid"}) {
    SCOPED_TRACE(name);
    EXPECT_THAT(
        ShowsADeadlySignal(absl::StrReplaceAll(whole, {{name, "Other"}})),
        Not(IsOk()));
  }
  EXPECT_THAT(ShowsADeadlySignal("SigPnd:\tx\n"), Not(IsOk()));
}

}  // namespace
}  // namespace dcfs

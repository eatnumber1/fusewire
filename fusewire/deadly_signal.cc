// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/deadly_signal.h"

// The SIG* names: include-cleaner looks for them in <signal.h>, not
// <csignal>.
// NOLINTNEXTLINE(modernize-deprecated-headers): the names' header.
#include <signal.h>

#include <cstdint>
#include <initializer_list>
#include <string_view>

#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"

namespace dcfs {
namespace {

// A signal set as the kernel prints it (fs/proc/array.c:render_sigset_t).
constexpr uint64_t SetOf(std::initializer_list<int> signals) {
  uint64_t set = 0;
  for (int signal : signals) set |= uint64_t{1} << (signal - 1);
  return set;
}

// Those of 1 to 31 that by default stop, continue or do nothing to a program
// (signal(7)). Every other one ends it, 32 to 64 too.
constexpr uint64_t kHarmless = SetOf(
    {SIGCHLD, SIGCONT, SIGURG, SIGWINCH, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU});

// What follows `name` and a colon in its line of `status`.
absl::StatusOr<std::string_view> ValueOf(std::string_view status,
                                         std::string_view name) {
  for (std::string_view line : absl::StrSplit(status, '\n')) {
    if (absl::ConsumePrefix(&line, name) && absl::ConsumePrefix(&line, ":")) {
      return absl::StripAsciiWhitespace(line);
    }
  }
  return InvalidArgumentErrorBuilder() << "no line " << name;
}

absl::StatusOr<uint64_t> SignalsOf(std::string_view status,
                                   std::string_view name) {
  ASSIGN_OR_RETURN(std::string_view value, ValueOf(status, name));
  uint64_t signals = 0;
  if (!absl::SimpleHexAtoi(value, &signals)) {
    return InvalidArgumentErrorBuilder()
           << name << " is no signal set: " << value;
  }
  return signals;
}

}  // namespace

absl::StatusOr<bool> ShowsADeadlySignal(std::string_view status) {
  ASSIGN_OR_RETURN(uint64_t pending, SignalsOf(status, "SigPnd"));
  ASSIGN_OR_RETURN(uint64_t shared, SignalsOf(status, "ShdPnd"));
  ASSIGN_OR_RETURN(uint64_t blocked, SignalsOf(status, "SigBlk"));
  ASSIGN_OR_RETURN(uint64_t ignored, SignalsOf(status, "SigIgn"));
  ASSIGN_OR_RETURN(uint64_t caught, SignalsOf(status, "SigCgt"));
  ASSIGN_OR_RETURN(std::string_view tracer, ValueOf(status, "TracerPid"));
  uint64_t deadly = SetOf({SIGKILL});
  if (tracer == "0") deadly |= ~(kHarmless | blocked | ignored | caught);
  return ((pending | shared) & deadly) != 0;
}

}  // namespace dcfs

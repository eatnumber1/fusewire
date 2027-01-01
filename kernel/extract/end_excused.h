// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The one use after free that end_once.h finds and lets pass. Where a fatal
// signal ends the wait for a synchronous INIT, fuse_send_init frees arguments
// that the server may still write the reply to (mended by upstream
// 64b0b5cacbd2). fusewire does not turn sync_init on in these releases.
#ifndef KERNEL_EXTRACT_END_EXCUSED_H_
#define KERNEL_EXTRACT_END_EXCUSED_H_

#include <array>
#include <string>
#include <string_view>
#include <utility>

#include "absl/algorithm/container.h"
#include "absl/container/btree_set.h"
#include "kernel/extract/program.h"
#include "kernel/extract/releases.h"

namespace dcfs {

// The first and the last release of each series that has the bug.
inline constexpr std::array<std::pair<Release, Release>, 4> kSyncInitFrees = {{
    {{.version = 6, .minor = 18, .patch = 25},
     {.version = 6, .minor = 18, .patch = 49}},
    {{.version = 7, .minor = 0, .patch = 14},
     {.version = 7, .minor = 0, .patch = 14}},
    {{.version = 7, .minor = 1, .patch = 0},
     {.version = 7, .minor = 1, .patch = 13}},
    {{.version = 7, .minor = 2, .patch = 0},
     {.version = 7, .minor = 2, .patch = 2}},
}};

constexpr bool SyncInitFrees(const Release &release) {
  return absl::c_any_of(kSyncInitFrees, [&](const auto &series) {
    return series.first <= release && release <= series.second;
  });
}

// Takes that refusal, a place and a reason, out of `refusals` of `kernel`. Adds
// one instead where a release of the bug has none, or where more than
// fuse_send_init names the function that frees: only who called it first is
// told, so that another could hide behind it.
void ExcuseSyncInit(
    std::string_view kernel, const FuseProgram &prog,
    absl::btree_set<std::pair<std::string, std::string>> &refusals);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_EXCUSED_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/served.h"

#include <linux/fuse.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <variant>
#include <vector>

#include "bedrock/span_of.h"
#include "fusewire/fuse_wire.h"

namespace dcfs {

bool Serves(uint32_t opcode) {
  for (size_t extra : {size_t{0}, size_t{1}}) {
    std::vector<char> message(sizeof(fuse_in_header) + extra, '\0');
    fuse_in_header header = {};
    header.len = static_cast<uint32_t>(message.size());
    header.opcode = opcode;
    Store(std::span<char>(message), header);
    auto decoded = DecodeDeviceMessage(
        message, opcode == FUSE_INIT ? SessionState::kAwaitingInit
                                     : SessionState::kInitialized);
    if (!decoded.ok() ||
        !std::holds_alternative<UnsupportedRequest>(decoded->body)) {
      return true;
    }
  }
  return false;
}

namespace {

// A flag added to InitFlag and not here does not compile (-Wswitch).
bool IsInitFlag(InitFlag flag) {
  switch (flag) {
    case InitFlag::kAsyncRead:
    case InitFlag::kPosixLocks:
    case InitFlag::kFlockLocks:
    case InitFlag::kExportSupport:
    case InitFlag::kBigWrites:
    case InitFlag::kDontMask:
    case InitFlag::kAutoInvalData:
    case InitFlag::kDoReaddirplus:
    case InitFlag::kReaddirplusAuto:
    case InitFlag::kAsyncDio:
    case InitFlag::kParallelDirops:
    case InitFlag::kPosixAcl:
    case InitFlag::kMaxPages:
    case InitFlag::kCacheSymlinks:
    case InitFlag::kHandleKillprivV2:
    case InitFlag::kInitExt:
    case InitFlag::kDirectIoAllowMmap:
    case InitFlag::kPassthrough:
    case InitFlag::kOverIoUring:
    case InitFlag::kHasSyncfs:
      return true;
  }
  return false;
}

}  // namespace

uint64_t GrantedFlags() {
  InitGrants grants(InitOffer{.flags = ~uint64_t{0}});
  constexpr int kBits = std::numeric_limits<uint64_t>::digits;
  for (int bit = 0; bit < kBits; ++bit) {
    InitFlag flag{uint64_t{1} << bit};
    if (IsInitFlag(flag)) grants.Grant(flag);
  }
  return grants.flags();
}

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FUSEWIRE_INIT_CHOICE_H_
#define FUSEWIRE_INIT_CHOICE_H_

#include <cstdint>

#include "fusewire/fuse_wire.h"

namespace dcfs {

// The most pages a write may span, which a file system may grant when the
// kernel offers FUSE_MAX_PAGES: libfuse's FUSE_DEFAULT_MAX_PAGES_LIMIT
// (lib/fuse_i.h, libfuse 3.18.2), so max_write is this many pages.
inline constexpr uint16_t kMaxWritePages = 256;

// What a file system answers an INIT: the flags it grants, of those offered,
// and the limits it names.
struct InitChoice {
  InitGrants grants;
  InitLimits limits;
};

}  // namespace dcfs

#endif  // FUSEWIRE_INIT_CHOICE_H_

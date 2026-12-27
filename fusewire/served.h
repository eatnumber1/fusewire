// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the decoder reads and a file system can grant, for the tests that set
// the wire format against the kernel's table.
#ifndef FUSEWIRE_SERVED_H_
#define FUSEWIRE_SERVED_H_

#include <cstdint>

namespace dcfs {

// Whether the decoder reads the arguments of `opcode`: any answer but
// UnsupportedRequest, to a header alone and to a header and a NUL.
bool Serves(uint32_t opcode);

// The INIT flags that a file system can grant a kernel that offers every one:
// each of InitFlag.
uint64_t GrantedFlags();

}  // namespace dcfs

#endif  // FUSEWIRE_SERVED_H_

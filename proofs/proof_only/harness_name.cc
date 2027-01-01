// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for the name of an entry, of any bytes and any length that
// a record can say: CheckName, which the server asks of each entry of a
// READDIRPLUS, refuses exactly the names at which a kernel refuses the answer,
// by the kernel's own conditions (dirent_names.h, from the table). Each way
// that the kernels have to ask it is compared, so that one release which takes
// another name is found.
//
// Trusted: the kernel's memchr finds a byte exactly where the name contains it,
// which the generator writes for it.
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "bedrock/proof/crucible.h"
#include "fusewire/replies.h"
#include "proofs/dirent_names.h"
#include "proofs/harness_common.h"

int main() {
  auto length = static_cast<uint32_t>(dcfs::CrucibleInt64("length"));
  dcfs::AnyBytes bytes(length);
  std::string_view name(bytes.bytes().data(), length);
  bool taken = fusewire::CheckName(name).ok();
  for (bool refused :
       dcfs::IsNameRefusedByAnyKernel({.namelen = length, .name = name})) {
    dcfs::Check(taken == !refused, "name");
  }
#ifdef VACUITY_ACCEPT
  dcfs::Check(!taken, "vacuity-accept");
#endif
#ifdef VACUITY_REFUSE
  dcfs::Check(taken, "vacuity-refuse");
#endif
  return 0;
}

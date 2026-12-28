// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for the refusals the header makes: `len` not the size of
// the message, a nonzero `total_extlen`, a request before INIT, a second INIT.
// The message is a whole GETATTR (OPCODE FUSE_GETATTR) or INIT (FUSE_INIT), as
// long as the table's row says or longer, as a later kernel's may be; or, with
// OTHER_THAN, of any length from the header's on and of any opcode but those,
// which are the ones that a proof of their own is of (harness_ops.cc, which
// puts the same checks into its expectation). So the refusals are proved of
// every opcode there is. `len`, `total_extlen`, the state and every other byte
// are symbolic.
#include <linux/fuse.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "bedrock/proof/crucible.h"
#include "bedrock/span_of.h"
#include "proofs/expectations.h"
#include "proofs/harness_common.h"
#include "proofs/row_shapes.h"

namespace dcfs {
namespace {

#ifdef OTHER_THAN
constexpr size_t kShortest = kHeader;
constexpr std::array kProvedElsewhere = {OTHER_THAN};

void AssumeOpcodeIsProvedHere(uint32_t opcode) {
  for (uint32_t other : kProvedElsewhere) Assume(opcode != other);
}
#else
constexpr size_t kShortest =
    kHeader + (OPCODE == FUSE_INIT ? kFuseInitShape0[0].size
                                   : kFuseGetattrShape0[0].size);

void AssumeOpcodeIsProvedHere(uint32_t opcode) { Assume(opcode == OPCODE); }
#endif

}  // namespace
}  // namespace dcfs

int main() {
  size_t size = dcfs::AnySize("size");
  dcfs::Assume(size >= dcfs::kShortest);
  dcfs::AnyBytes bytes(size);
  std::span<const char> message = bytes.bytes();
  auto header = dcfs::Load<fuse_in_header>(message);
  dcfs::AssumeOpcodeIsProvedHere(header.opcode);
  bool initialized = (dcfs::CrucibleInt8("state") & 1) != 0;
  auto decoded = dcfs::Decode(message, dcfs::StateOf(initialized));
  bool state_allows = (header.opcode == FUSE_INIT) != initialized;
  bool header_ok =
      header.len == size && header.total_extlen == 0 && state_allows;
  dcfs::Check(decoded.ok() == header_ok, "header");
  return 0;
}

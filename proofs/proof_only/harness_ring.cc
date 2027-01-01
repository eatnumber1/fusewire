// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for one opcode (OPCODE) as the ring delivers it: for any
// header, any 128 bytes of `op_in` and any payload, DecodeRingRequest accepts
// exactly those whose opcode header and payload, set one after the other, the
// table's row places, and decodes each part to what they hold there. The
// opcode header has no length of its own: it is what `len` says beyond the
// header and the payload, and a proof reads that `len` as any number. What is
// in `op_in` and what in the payload is each kernel's (row_shapes.h). The bytes
// of `op_in` behind it are an older request's, and any too. INIT, which no ring
// delivers, is refused whatever it holds.
#include <linux/fuse.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "bedrock/span_of.h"
#include "fusewire/decoder_reference.h"
#include "fusewire/fuse_wire.h"
#include "proofs/expectations.h"
#include "proofs/harness_common.h"
#include "proofs/row_shapes.h"

namespace dcfs {
namespace {

constexpr uint32_t kOpcode = OPCODE;
constexpr std::span<const RowItem> kRow = ShapeFromAnyKernel(kOpcode);
constexpr size_t kOpIn = sizeof(fuse_uring_req_header::op_in);

constexpr std::span<const size_t> kInOpIn = InOpInByAnyKernel(kOpcode);
static_assert(!kInOpIn.empty(), "an opcode that no ring has");

// Whether each ring has structs alone in `op_in`, and has the room for them.
constexpr bool OpInHoldsThem() {
  for (size_t items : kInOpIn) {
    size_t size = 0;
    for (const RowItem &item : kRow.first(items)) {
      if (item.kind != RowItemKind::kStruct) return false;
      size += item.size;
    }
    if (size > kOpIn) return false;
  }
  return true;
}
static_assert(OpInHoldsThem());

// The size of the opcode header, which is the first `items` of the row.
constexpr size_t OpHeaderSize(size_t items) {
  size_t size = 0;
  for (const RowItem &item : kRow.first(items)) size += item.size;
  return size;
}

// Whether `len` is that of a request with the first `items` of the row in
// `op_in` and `payload` bytes behind them. Where nothing follows the last
// struct, a later kernel may send a longer one, whose end is ignored, up to all
// of `op_in`.
bool IsLengthOf(size_t items, size_t payload, size_t len) {
  size_t size = OpHeaderSize(items);
  size_t rest = kHeader + payload;
  bool may_have_grown = kRow.size() == items;
  return len >= rest + size && len <= rest + (may_have_grown ? kOpIn : size);
}

// The proof for a ring that has the first `items` of the row in `op_in`. The
// size is a constant for the tool, which would fork on a copy of a symbol's.
template <size_t items>
void Prove() {
  RowShape shape;
  shape.items.reserve(kRow.size());
  for (const RowItem &item : kRow) shape.items.push_back(item);
  // The opcode header and the payload one after the other, as the device has
  // them; the payload ends where the allocation does, so that a read past it
  // leaves it.
  constexpr size_t kOpHeader = OpHeaderSize(items);
  size_t size = AnySize("size");
  Assume(std::in_range<ptrdiff_t>(kOpHeader + size));
  AnyBytes args_bytes(kOpHeader + size);
  AnyBytes header_bytes(kHeader);
  AnyBytes op_in(kOpIn);
  std::span<const char> args = args_bytes.bytes();
  std::span<const char> payload = args.subspan(kOpHeader);
  std::ranges::copy(args.first(kOpHeader), op_in.writable().begin());
  std::span<const char> header = header_bytes.bytes();
  AssumeOpcode(header, kOpcode);

  auto in = Load<fuse_in_header>(header);
  bool right_length = IsLengthOf(items, size, in.len);
  // Where the row places the parts matters only of a request that the rest lets
  // through: any other is to be refused.
  std::optional<RowLayout> layout;
  if (kOpcode != FUSE_INIT && in.total_extlen == 0 && right_length) {
    layout = PlaceInRow(shape, std::string_view(args.data(), args.size()));
  }

  auto decoded = DecodeRingRequest(header, op_in.bytes(), payload);
  Check(decoded.ok() == layout.has_value(), "verdict");
#ifdef VACUITY_ACCEPT
  if (decoded.ok()) Check(false, "vacuity-accept");
#endif
#ifdef VACUITY_REFUSE
  if (!decoded.ok()) Check(false, "vacuity-refuse");
#endif
  if (decoded.ok() && layout.has_value()) {
    CheckHeader(decoded->header, header);
    CheckFields<kOpcode>(Disproof{}, decoded->body, args, *layout);
  }
}

template <size_t... ways>
void ProveEach(std::index_sequence<ways...> /*ways*/) {
  (Prove<kInOpIn[ways]>(), ...);
}

}  // namespace
}  // namespace dcfs

int main() {
  dcfs::ProveEach(std::make_index_sequence<dcfs::kInOpIn.size()>());
  return 0;
}

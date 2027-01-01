// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// crux-llvm harness for one opcode (OPCODE) as the ring delivers it: for any
// header, any 128 bytes of `op_in` and any payload, DecodeRingRequest accepts
// exactly those whose opcode header and payload, set one after the other, the
// table's row places, and decodes each part to what they hold there. The
// opcode header has no length of its own: it is what `len` says beyond the
// header and the payload, and a proof reads that `len` as any number. The
// bytes of `op_in` behind it are an older request's, and any too. INIT, which
// no ring delivers, is refused whatever it holds.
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

// The size of the opcode header of `row`: its struct, which is the first item.
constexpr size_t OpHeaderSize(std::span<const RowItem> row) {
  if (row.empty() || row[0].kind != RowItemKind::kStruct) return 0;
  return row[0].size;
}
constexpr size_t kOpHeader = OpHeaderSize(kRow);
static_assert(kOpHeader <= kOpIn, "a struct that the ring has no room for");

// Whether the row has a struct after its first item.
constexpr bool HasALaterStruct(std::span<const RowItem> row) {
  for (size_t i = 1; i < row.size(); ++i) {
    if (row[i].kind == RowItemKind::kStruct) return true;
  }
  return false;
}
static_assert(!HasALaterStruct(kRow), "a struct that is no opcode header");

// Whether `len` is that of a request of `row` whose payload has `payload`
// bytes. Where nothing follows the row's struct, a later kernel may send a
// longer one, whose end is ignored, up to all of `op_in`.
bool IsLengthOf(std::span<const RowItem> row, size_t payload, size_t len) {
  size_t size = OpHeaderSize(row);
  size_t rest = kHeader + payload;
  bool may_have_grown = row.size() == (size > 0 ? 1 : 0);
  return len >= rest + size && len <= rest + (may_have_grown ? kOpIn : size);
}

}  // namespace
}  // namespace dcfs

int main() {
  dcfs::RowShape shape;
  shape.items.reserve(dcfs::kRow.size());
  for (const dcfs::RowItem &item : dcfs::kRow) shape.items.push_back(item);
  // The opcode header and the payload one after the other, as the device has
  // them; the payload ends where the allocation does, so that a read past it
  // leaves it.
  size_t size = dcfs::AnySize("size");
  dcfs::Assume(std::in_range<ptrdiff_t>(dcfs::kOpHeader + size));
  dcfs::AnyBytes args_bytes(dcfs::kOpHeader + size);
  dcfs::AnyBytes header_bytes(dcfs::kHeader);
  dcfs::AnyBytes op_in(dcfs::kOpIn);
  std::span<const char> args = args_bytes.bytes();
  std::span<const char> payload = args.subspan(dcfs::kOpHeader);
  std::ranges::copy(args.first(dcfs::kOpHeader), op_in.writable().begin());
  std::span<const char> header = header_bytes.bytes();
  dcfs::AssumeOpcode(header, dcfs::kOpcode);

  auto in = dcfs::Load<fuse_in_header>(header);
  bool right_length = dcfs::IsLengthOf(dcfs::kRow, size, in.len);
  // Where the row places the parts matters only of a request that the rest lets
  // through: any other is to be refused.
  std::optional<dcfs::RowLayout> layout;
  if (dcfs::kOpcode != FUSE_INIT && in.total_extlen == 0 && right_length) {
    layout =
        dcfs::PlaceInRow(shape, std::string_view(args.data(), args.size()));
  }

  auto decoded = dcfs::DecodeRingRequest(header, op_in.bytes(), payload);
  dcfs::Check(decoded.ok() == layout.has_value(), "verdict");
#ifdef VACUITY_ACCEPT
  if (decoded.ok()) dcfs::Check(false, "vacuity-accept");
#endif
#ifdef VACUITY_REFUSE
  if (!decoded.ok()) dcfs::Check(false, "vacuity-refuse");
#endif
  if (decoded.ok() && layout.has_value()) {
    dcfs::CheckHeader(decoded->header, header);
    dcfs::CheckFields<dcfs::kOpcode>(dcfs::Disproof{}, decoded->body, args,
                                     *layout);
  }
  return 0;
}

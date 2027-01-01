// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What fs/iomap does with what fs/fuse gives it to be given back: a pointer in
// a `void *`, of a field or a parameter, and the struct that such a field is
// in. It may ask whether there is one and give it on, and nothing else. Each
// other use refuses, as does each function that is given such a struct and
// whose source is neither here nor read (kernel_functions.h).
//
// Those of fs/iomap that are asked are the functions that fs/fuse calls or
// names, and each that one of them names, itself or in a table of functions.
#ifndef KERNEL_EXTRACT_OUTSIDE_SLOTS_H_
#define KERNEL_EXTRACT_OUTSIDE_SLOTS_H_

#include <array>
#include <string>
#include <string_view>

#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "kernel/extract/program.h"
#include "kernel/extract/syntax_gate.h"

namespace dcfs {

// The files that `outside`, below, has the functions of.
inline constexpr std::array<std::string_view, 2> kIomapFiles = {
    "fs/iomap/", "include/linux/iomap.h"};

// Why what `ours` stores in `filled`, slots `RECORD.FIELD`, may not come back
// as it was: `FILE:FUNC: WHY`. `outside` are the functions of fs/iomap.
absl::btree_set<std::string> OutsideSlotRefusals(
    const FuseProgram &ours, const FuseProgram &outside,
    const TrackedTypes &types, const absl::flat_hash_set<std::string> &filled);

// RunSyntaxGate with `config`, to which it adds the functions of fs/iomap and
// the slots that they fill; and OutsideSlotRefusals of what is stored in those.
SyntaxGateResult RunGateWithOutside(const FuseProgram &ours,
                                    const FuseProgram &outside,
                                    const TrackedTypes &types,
                                    SyntaxGateConfig config);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_OUTSIDE_SLOTS_H_

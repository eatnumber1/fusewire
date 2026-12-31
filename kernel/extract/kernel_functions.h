// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The functions outside fs/fuse that syntax_gate.h lets fs/fuse give an object,
// a file or an address in one. The gate does not read their source: somebody
// did, once, and wrote here what they do with it. A name means that function
// only where each declaration of it is in `header` and has the type `type`.
//
// To add a row, read the function in the kernel's source, with each that it
// gives the object to, and say in `clause` what becomes of it.
#ifndef KERNEL_EXTRACT_KERNEL_FUNCTIONS_H_
#define KERNEL_EXTRACT_KERNEL_FUNCTIONS_H_

#include <span>
#include <string_view>

namespace dcfs {

// What a function does with the object, the file or the address of a part that
// it is given, the strongest of these that holds.
enum class Handling {
  kMakes,       // it is given none; what it returns is new, or a file with a
                // reference of its own
  kReads,       // it reads it, and may change fields of it by their names
  kGivesOn,     // it returns it, or an error or a truth value made of it
  kKeeps,       // it, or who it gives it to, has the address after it returned
  kFrees,       // it frees it, or gives up a reference that may be the last
  kWritesOver,  // it copies bytes over it
};

struct KernelFunction {
  std::string_view name;
  // Where it is declared, as `include/linux/fs.h`.
  std::string_view header;
  // Its type as it is declared, as clang writes it.
  std::string_view type;
  Handling does;
  // What it does with the object.
  std::string_view clause;
};

// Sorted by name. One name may have two types, in different releases.
std::span<const KernelFunction> KernelFunctions();

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_KERNEL_FUNCTIONS_H_

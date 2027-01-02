// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What no pass over fs/fuse would see. A pass that asks which function sets a
// field, or calls another, asks for a name. C can do both without one, and
// then the pass finds nothing and says what it says of code that does nothing.
// So what has no name is refused here, for all of them: a call by a pointer
// that is in no field, or in one of a variable; what is done with a number or a
// pointer in a struct of fs/fuse but to load it and to store in it by its name,
// where somebody may store there; and a struct that is filled, cleared or
// copied at once, or goes as its bytes to who may do so, or to assembly, or to
// what runs as a variable goes out of scope, but for what a variable starts
// with, where the passes read that.
#ifndef KERNEL_EXTRACT_UNSEEN_FORMS_H_
#define KERNEL_EXTRACT_UNSEEN_FORMS_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clang/AST/ASTContext.h"

namespace dcfs {

// `KERNEL FILE:FUNC not derived: what it stores and calls: WHY` for each
// function of fs/fuse, or variable of a file there, that has such a form.
std::vector<std::string> UnseenForms(std::string_view kernel,
                                     std::span<clang::ASTContext *const> units,
                                     std::string_view root);

// The fields, `STRUCT.FIELD`, that the kernels store in where no pass sees it,
// and which are not refused: `FIELD in FUNC` where only that one does. No pass
// may ask who stores one; unseen_forms_test.cc reads the passes for that.
std::span<const std::string_view> FieldsStoredUnseen();

// The fields of which a function of bit_ops.h stores one bit. Only a pass that
// knows those may ask who stores one.
std::span<const std::string_view> FieldsOfBits();

// The fields that a struct may have from where no pass looks. No pass may ask
// for one by its name; unseen_forms_test.cc reads the passes for that.
std::span<const std::string_view> FieldsUnasked();

// The fields of the messages that no variable may start with. Each that a pass
// asks for by its name has to be one; unseen_forms_test.cc reads the passes for
// that.
std::span<const std::string_view> FieldsNamed();

// The fields of structs outside fs/fuse that are asked what is done with them.
// Each that a pass asks for by its name has to be one; unseen_forms_test.cc
// reads the passes for that.
std::span<const std::string_view> FieldsAsked();

// `STRUCT in FUNC` where a struct is filled or copied at once and nobody has
// looked what the passes say for it: a gap, which row_gaps.txt names.
std::vector<std::string_view> WholesUnread();

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_UNSEEN_FORMS_H_

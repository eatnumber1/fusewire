// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What end_runner.h knows at one place of one path: which object each local
// has, and of each object whether `end` may run on it. No two states are
// joined, so nothing here says "one of these": what a path does not know is
// kUnknown, and end_runner.cc refuses to send, arm or free that.
#ifndef KERNEL_EXTRACT_END_STATE_H_
#define KERNEL_EXTRACT_END_STATE_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"

namespace dcfs {

// The value of an expression.
struct EndValue {
  enum class Kind {
    kUnknown,
    kNull,      // of a pointer
    kError,     // of a pointer: an error, or null; no object
    kZero,      // of a number
    kNonZero,
    kObject,    // `object` of the state's heap, or an address in it: where
                // `decl` is a field, that of this field, which is no struct
    kTable,     // the address of the global `decl`
    kFunction,  // of `decl`
    kEnd,       // what `end` of the arguments `object` is
    // Of a number (end_numbers.h):
    kNatural,   // not negative
    kNegative,  // below 0
    kTaken,     // the bytes that one call took off the iterator that the
                // variable `decl` points to
    kSum,       // those of some such calls, each of them once
  };
  Kind kind = Kind::kUnknown;
  int object = -1;
  const clang::Decl *absl_nullable decl = nullptr;
  bool is_int = false;  // of kNonZero: an `int` of it is not 0 either

  bool operator==(const EndValue &) const = default;
  bool Is(Kind other) const { return kind == other; }
  bool HasObject() const { return object >= 0; }
};

// Where the arguments of a request are, from the best to the worst.
enum class Flight {
  kHome,    // nobody has sent them
  kOut,     // sent, with no `end` to run
  kMaybe,   // `end` may run on them, once, later or before
  kFlight,  // sent on this path: `end` will run on them
};

// A struct, with the structs that are in it by value.
struct EndObject {
  // Its outermost type that is known; empty for none.
  std::string record = {};
  // The pointers in it that are known, by `RECORD.FIELD`. Where that is not one
  // place, `RECORD.FIELD#`, with a number behind it, are what it may be.
  absl::btree_map<std::string, EndValue> fields = {};
  // Of the fuse_args in it.
  bool end_set = true;  // `end` may be other than null
  Flight flight = Flight::kMaybe;
  bool attached = false;  // to a request that this path alone has
  bool kept = false;  // by a request that nothing names any more
  bool held = false;  // by one that a caller of this function names
  bool lost = false;  // with a request that nobody has any more, never sent
  // Each flag in it was 0 at first, and this path set none but these, by
  // `RECORD.FIELD`.
  bool flags_known = false;
  absl::btree_set<std::string> flags_set = {};
  // What kSteadyField of it is, as far as this path asked or set it.
  std::optional<bool> steady = std::nullopt;
  bool cell = false;  // it is a local number, whose value is kValueOfCell
  // Who has it.
  bool fresh = false;   // it was made on this path, so no other name has it
  bool others = true;   // other threads, or code that is not read, may have it
  // The link, as LinkIn names it, of the list that it was found in and is still
  // in; empty for none.
  std::string listed = {};
  bool last_reference = false;
  bool stale = false;  // another name of it may have had the last reference
  bool zeroed = false;  // what is not in `fields` is null
  bool maybe_null = false;
  bool maybe_error = false;  // what IS_ERR says of it is not known
  bool freed = false;
  bool ending = false;  // `end` was called with it, which has it alone
  bool inside = false;  // it may be an address in a fuse_args that others have
  // Of a fuse_req.
  EndValue sent = {};       // the arguments that it was sent with, which it
                            // has until it is finished or freed
  bool unfinished = false;  // FR_FINISHED was clear when it was sent
  bool finished = false;  // this path set FR_FINISHED
  bool ended = false;     // and ran `end`
};

struct EndState {
  absl::btree_map<const clang::VarDecl *, EndValue> variables = {};
  // The values of the expressions that are operands of what comes next.
  absl::btree_map<const clang::Expr *, EndValue> operands = {};
  std::vector<EndObject> heap = {};

  EndObject &At(const EndValue &value) {
    return heap[static_cast<size_t>(value.object)];
  }
  EndValue Add(EndObject object);
};

// `value` and `heap`, as text that is the same for the same. For that,
// WithoutGarbage numbers the objects.
std::string KeyOf(const EndValue &value);
std::string KeyOf(const std::vector<EndObject> &heap);
std::string KeyOf(const EndState &state);

// Drops the objects that nothing names but the first `kept`, and numbers the
// others in the order they are found.
void WithoutGarbage(EndState &state, size_t kept);

}  // namespace dcfs

#endif  // KERNEL_EXTRACT_END_STATE_H_

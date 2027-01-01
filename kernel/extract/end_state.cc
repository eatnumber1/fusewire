// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_state.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"

namespace dcfs {
namespace {

// Numbers the objects of a heap anew, as they are found.
class Renumbering {
 public:
  Renumbering(std::vector<EndObject> &heap, size_t kept)
      : heap_(heap), number_(heap.size(), -1) {
    for (size_t i = 0; i < kept; ++i) {
      number_[i] = static_cast<int>(i);
      order_.push_back(i);
    }
  }

  void Find(EndValue &value) {
    if (!value.HasObject()) {
      return;
    }
    int &number = number_[static_cast<size_t>(value.object)];
    if (number < 0) {
      number = static_cast<int>(order_.size());
      order_.push_back(static_cast<size_t>(value.object));
    }
    value.object = number;
  }

  std::vector<EndObject> Finish() {
    std::vector<EndObject> next;
    // Find adds to `order_`.
    while (next.size() < order_.size()) {
      next.push_back(std::move(heap_[order_[next.size()]]));
      for (auto &[name, value] : next.back().fields) {
        Find(value);
      }
      Find(next.back().sent);
    }
    // A request that is dropped with its arguments never runs their `end`, but
    // has them.
    for (size_t i = 0; i < heap_.size(); ++i) {
      if (number_[i] >= 0) {
        continue;
      }
      Keep(heap_[i].sent, next);
      auto args = heap_[i].fields.find("fuse_req.args");
      if (args != heap_[i].fields.end() &&
          args->second.Is(EndValue::Kind::kObject)) {
        int number = number_[static_cast<size_t>(args->second.object)];
        if (number >= 0) {
          EndObject &object = next[static_cast<size_t>(number)];
          object.lost |= object.attached;
          object.attached = false;
        }
      }
    }
    return next;
  }

 private:
  // `args` were sent with a request that is dropped.
  void Keep(const EndValue &args, std::vector<EndObject> &next) const {
    if (!args.HasObject()) {
      return;
    }
    if (int number = number_[static_cast<size_t>(args.object)]; number >= 0) {
      next[static_cast<size_t>(number)].kept = true;
    }
  }

  std::vector<EndObject> &heap_;
  std::vector<int> number_;
  std::vector<size_t> order_ = {};
};

}  // namespace

EndValue EndState::Add(EndObject object) {
  heap.push_back(std::move(object));
  return {.kind = EndValue::Kind::kObject,
          .object = static_cast<int>(heap.size()) - 1};
}

std::string KeyOf(const EndValue &value) {
  return absl::StrCat(static_cast<int>(value.kind), ",", value.object, ",",
                      absl::Hex(reinterpret_cast<uintptr_t>(value.decl)),
                      value.is_int ? "i" : "");
}

std::string KeyOf(const std::vector<EndObject> &heap) {
  std::string key;
  for (const EndObject &o : heap) {
    absl::StrAppend(&key, "[", o.record, " ", static_cast<int>(o.flight),
                    " ", KeyOf(o.sent), " ");
    for (bool each : {o.end_set, o.attached, o.kept, o.held, o.lost, o.cell, o.steady.has_value(),
                      o.steady.value_or(false), o.flags_known, o.unfinished, o.fresh,
                      o.others, o.listed, o.last_reference, o.stale, o.zeroed,
                      o.maybe_null, o.maybe_error, o.freed, o.finished,
                      o.ended}) {
      key.push_back(each ? '1' : '0');
    }
    for (const auto &[name, value] : o.fields) {
      absl::StrAppend(&key, " ", name, "=", KeyOf(value));
    }
    for (const std::string &flag : o.flags_set) {
      absl::StrAppend(&key, " ", flag);
    }
    absl::StrAppend(&key, "]");
  }
  return key;
}

std::string KeyOf(const EndState &state) {
  std::string key = KeyOf(state.heap);
  for (const auto &[variable, value] : state.variables) {
    absl::StrAppend(&key, " ",
                    absl::Hex(reinterpret_cast<uintptr_t>(variable)), "=",
                    KeyOf(value));
  }
  for (const auto &[operand, value] : state.operands) {
    absl::StrAppend(&key, " ", absl::Hex(reinterpret_cast<uintptr_t>(operand)),
                    "=", KeyOf(value));
  }
  return key;
}

void WithoutGarbage(EndState &state, size_t kept) {
  Renumbering renumbering(state.heap, kept);
  for (auto &[variable, value] : state.variables) {
    renumbering.Find(value);
  }
  for (auto &[operand, value] : state.operands) {
    renumbering.Find(value);
  }
  state.heap = renumbering.Finish();
}

}  // namespace dcfs

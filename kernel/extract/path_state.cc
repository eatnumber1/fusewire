// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/path_state.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "kernel/extract/path_body.h"

namespace dcfs {
namespace {

using Kind = PathValue::Kind;

// Whether `v` leads to memory.
bool HasBase(const PathValue &v) {
  return v.kind == Kind::kPointer || v.kind == Kind::kWithin;
}

// The new names of bases.
class Names {
 public:
  // That of `base`, which is reached; -1 stays.
  int Reach(int base) {
    if (base < 0) {
      return -1;
    }
    auto [it, is_new] = to_.try_emplace(base, static_cast<int>(to_.size()));
    if (is_new) {
      reached_.push_back(base);
    }
    return it->second;
  }
  // That of `base`, or -1 when it was not reached.
  int Of(int base) const {
    auto it = to_.find(base);
    return it == to_.end() ? -1 : it->second;
  }
  // By their new names.
  const std::vector<int> &reached() const { return reached_; }

 private:
  absl::flat_hash_map<int, int> to_;
  std::vector<int> reached_;
};

void ReachFrom(std::vector<PathFrame> &frames, Names &names) {
  for (PathFrame &f : frames) {
    for (auto &[var, base] : f.locals) {
      base = names.Reach(base);
    }
    for (auto &[e, v] : f.values) {
      v.base = names.Reach(v.base);
    }
    f.returned.base = names.Reach(f.returned.base);
  }
}

void RenameDebts(std::vector<PathDebt> &debts, const Names &names) {
  // Memory that nothing leads to is never freed: one such is as bad as two.
  absl::flat_hash_set<std::string> lost;
  std::vector<PathDebt> kept;
  for (PathDebt &d : debts) {
    d.cell.first = names.Of(d.cell.first);
    d.object = names.Of(d.object);
    if (d.cell.first >= 0 || lost.insert(d.field).second) {
      kept.push_back(std::move(d));
    }
  }
  debts = std::move(kept);
}

// `ranges` in order, those that touch as one: the same bits are the same text.
std::vector<PathRange> Merged(std::vector<PathRange> ranges) {
  absl::c_sort(ranges, [](const PathRange &a, const PathRange &b) {
    return a.from < b.from;
  });
  std::vector<PathRange> merged;
  for (const PathRange &one : ranges) {
    if (merged.empty() || merged.back().to < one.from) {
      merged.push_back(one);
    } else {
      merged.back().to = std::max(merged.back().to, one.to);
    }
  }
  return merged;
}

// The widths of the cells that `s` still has.
absl::btree_map<PathCell, int64_t> RenamedWidths(const PathState &s,
                                                 const Names &names) {
  absl::btree_map<PathCell, int64_t> renamed;
  for (const auto &[cell, bits] : s.widths) {
    int now = names.Of(cell.first);
    if (now >= 0 && s.cells.contains(cell)) {
      renamed[{now, cell.second}] = bits;
    }
  }
  return renamed;
}

// What `one` is where `zero`, a pointer or whether one is not 0, is 0.
PathValue WithZero(const PathValue &one, const PathValue &zero) {
  if (one.base != zero.base || one.n != zero.n) {
    return one;
  }
  if (one.kind == Kind::kPointer) {
    return PathValue::Int(0);
  }
  return one.kind == Kind::kTruth ? PathValue::Int(one.negated ? 1 : 0) : one;
}

// The flags `all`, as one number.
int BitsOf(std::initializer_list<bool> all) {
  int bits = 0;
  for (bool one : all) {
    bits = (bits * 2) + (one ? 1 : 0);
  }
  return bits;
}

std::string TextOf(const PathValue &v) {
  return absl::StrCat(static_cast<int>(v.kind), ",", v.n, ",", v.base, ",",
                      BitsOf({v.negated}), ",",
                      absl::Hex(reinterpret_cast<uintptr_t>(v.decl)), ";");
}

std::string TextOf(const PathBase &b) {
  PathCell from = b.from.value_or(PathCell{-1, 0});
  return absl::StrCat(
      absl::Hex(reinterpret_cast<uintptr_t>(b.var)), ",",
      absl::Hex(reinterpret_cast<uintptr_t>(b.end)), ",",
      BitsOf({b.nonzero, b.zeroed, b.allocated, b.counted, b.filled, b.empty,
              b.ended, b.dropped, b.in_file, b.own, b.was_read, b.given,
              b.may_hold, b.holds, b.lent, b.other_end, b.opened.has_value(),
              b.opened.value_or(false)}),
      BitsOf({b.kept, b.of_kiocb, b.away}), ",", b.at.value_or(-1), ",",
      b.first, ",", b.taken, ",", b.sent_by, ",", absl::StrJoin(b.held_by, " "),
      ",", b.of_file, ",", b.handle_of, ",", absl::StrJoin(b.handles, " "), ",",
      from.first, ",", from.second, ",", b.field, ",",
      absl::StrJoin(b.lost, " ",
                    [](std::string *absl_nonnull out, const PathRange &r) {
                      absl::StrAppend(out, r.from, "-", r.to);
                    }),
      ";");
}

std::string TextOf(const std::vector<PathDebt> &debts) {
  std::string text = "|";
  for (const PathDebt &d : debts) {
    absl::StrAppend(&text, d.cell.first, ",", d.cell.second, ",", d.object, ",",
                    d.field, ";");
  }
  return text;
}

// Notes what becomes of the references of each base of `s` that is not reached.
void NoteLost(PathState &s, const Names &names) {
  for (auto &[old, b] : s.bases) {
    if (names.Of(old) >= 0) {
      continue;
    }
    if (b.in_file && b.first > 0) {
      s.filed = true;
      b.first = 0;
    }
    if (b.in_file && b.dropped) {
      s.closed = true;
    }
    s.gave = s.gave || PathState::IsLeft(b);
  }
}

}  // namespace

int PathState::NewBase(PathBase b) {
  bases[next] = std::move(b);
  return next++;
}

PathValue PathState::New(PathBase b) {
  return PathValue::At(NewBase(std::move(b)), 0);
}

std::vector<std::pair<PathCell, PathValue>> PathState::CellsOf(int base) const {
  return {cells.lower_bound({base, INT64_MIN}),
          cells.lower_bound({base + 1, INT64_MIN})};
}

absl::btree_set<int> PathState::LocalsFrom(const PathValue &v) const {
  absl::btree_set<int> found;
  std::vector<PathValue> work = {v};
  while (!work.empty()) {
    PathValue one = work.back();
    work.pop_back();
    if (!HasBase(one) || !IsLocal(one.base) || !found.insert(one.base).second) {
      continue;
    }
    for (const auto &[cell, in] : CellsOf(one.base)) {
      work.push_back(in);
    }
  }
  return found;
}

void PathState::Put(PathCell cell, int64_t bits, const PathValue &v) {
  PathRange over = RangeOf(cell.second, bits);
  std::vector<PathRange> &lost = bases.at(cell.first).lost;
  for (const auto &[at, in] : CellsOf(cell.first)) {
    if (PathRange had = RangeOf(at.second, widths[at]); had.Meets(over)) {
      lost.push_back(had);
      cells.erase(at);
    }
  }
  std::vector<PathRange> left;
  for (const PathRange &one : lost) {
    for (PathRange part :
         {PathRange{.from = one.from, .to = std::min(one.to, over.from)},
          PathRange{.from = std::max(one.from, over.to), .to = one.to}}) {
      if (part.from < part.to) {
        left.push_back(part);
      }
    }
  }
  lost = Merged(std::move(left));
  cells[cell] = v;
  widths[cell] = bits;
}

void PathState::Lose(int base) {
  EraseCells([&](const auto &cell) { return cell.first.first == base; });
  bases.at(base).lost = {{.from = INT64_MIN, .to = INT64_MAX}};
}

void PathState::Lose(PathCell cell, int64_t bits) {
  Put(cell, bits, {});
  cells.erase(cell);
  std::vector<PathRange> &lost = bases.at(cell.first).lost;
  lost.push_back(RangeOf(cell.second, bits));
  lost = Merged(std::move(lost));
}

std::optional<PathValue> PathState::Held(PathCell cell, int64_t bits) const {
  PathRange asked = RangeOf(cell.second, bits);
  const PathBase &in = bases.at(cell.first);
  bool lost = absl::c_any_of(
      in.lost, [&](const PathRange &one) { return one.Meets(asked); });
  for (const auto &[at, v] : CellsOf(cell.first)) {
    PathRange had = RangeOf(at.second, widths.at(at));
    if (had == asked) {
      return v;
    }
    lost = lost || had.Meets(asked);
  }
  if (lost) {
    return PathValue{};
  }
  return in.zeroed ? std::optional(PathValue::Int(0)) : std::nullopt;
}

void PathState::DropShared() {
  EraseCells([&](const auto &cell) { return IsShared(cell.first.first); });
  for (auto &[id, b] : bases) {
    b.zeroed = b.zeroed && b.var != nullptr;
  }
}

absl::btree_set<int> PathState::Give(const std::vector<PathValue> &arguments) {
  absl::btree_set<int> given;
  for (const PathValue &v : arguments) {
    if (HasBase(v)) {
      given.insert(v.base);
    }
    for (int base : LocalsFrom(v)) {
      for (const auto &[cell, in] : CellsOf(base)) {
        if (HasBase(in)) {
          given.insert(in.base);
        }
        cells.erase(cell);
      }
      bases.at(base).zeroed = false;
    }
  }
  return given;
}

PathValue PathState::Get(const clang::Expr *absl_nonnull e) const {
  const auto &values = frames.back().values;
  auto it = values.find(e->IgnoreParens());
  return it == values.end() ? PathValue{} : it->second;
}

int PathState::LocalOf(const clang::VarDecl *absl_nonnull var) {
  // A variable of a function that called is reached by its address alone.
  auto [it, is_new] = frames.back().locals.try_emplace(var, -1);
  if (is_new) {
    it->second = NewBase({.var = var});
  }
  return it->second;
}

std::optional<bool> PathState::Truth(const PathValue &v) const {
  switch (v.kind) {
    case Kind::kInt:
      return v.n != 0;
    case Kind::kNonZero:
    case Kind::kError:
    case Kind::kWithin:
    case Kind::kStatic:
      return true;
    case Kind::kPointer:
    case Kind::kTruth: {
      const PathBase &b = bases.at(v.base);
      if (b.var != nullptr || (b.nonzero && v.n == 0) ||
          (b.at == v.n && b.first + b.taken > 0)) {
        return !v.negated;
      }
      return std::nullopt;
    }
    case Kind::kAny:
      return std::nullopt;
  }
}

PathValue PathState::TruthOf(PathValue v, bool negate) const {
  if (std::optional<bool> known = Truth(v)) {
    return PathValue::Int(*known != negate ? 1 : 0);
  }
  if (v.kind != Kind::kAny) {
    v.negated = v.negated != negate;
    v.kind = Kind::kTruth;
  }
  return v;
}

bool PathState::Learn(const PathValue &v, bool nonzero) {
  if (std::optional<bool> known = Truth(v)) {
    return *known == nonzero;
  }
  if (v.kind == Kind::kAny) {
    return true;
  }
  PathBase &b = bases.at(v.base);
  if (nonzero != v.negated) {
    b.nonzero = b.nonzero || v.n == 0;
    return true;
  }
  if (b.sent_by >= 0 && v.n == 0) {
    bases.at(b.sent_by).empty = true;
  }

  for (PathFrame &f : frames) {
    for (auto &[e, one] : f.values) {
      one = WithZero(one, v);
    }
    f.returned = WithZero(f.returned, v);
  }
  for (auto &[cell, one] : cells) {
    one = WithZero(one, v);
  }
  return true;
}

void PathState::Rename() {
  Names names;
  ReachFrom(frames, names);
  absl::btree_map<PathCell, PathValue> renamed;
  absl::btree_map<int, PathBase> kept;
  // What is reached grows as it is gone through.
  for (size_t i = 0; i < names.reached().size(); ++i) {
    int now = static_cast<int>(i);
    int old = names.reached()[i];
    PathBase b = bases.at(old);
    b.sent_by = names.Reach(b.sent_by);
    b.of_file = names.Reach(b.of_file);
    b.handle_of = names.Reach(b.handle_of);
    for (int &object : b.handles) {
      object = names.Reach(object);
    }
    absl::c_sort(b.handles);
    kept[now] = std::move(b);
    for (auto [cell, v] : CellsOf(old)) {
      v.base = names.Reach(v.base);
      renamed[{now, cell.second}] = v;
    }
  }
  for (auto &[now, b] : kept) {
    // Memory of others that this path no longer leads to stays as it is.
    b.kept = b.kept || absl::c_any_of(b.held_by, [&](int memory) {
               return names.Of(memory) < 0 && !bases.at(memory).allocated;
             });
    absl::c_transform(b.held_by, b.held_by.begin(),
                      [&](int memory) { return names.Of(memory); });
    std::erase(b.held_by, -1);
    absl::c_sort(b.held_by);
    if (b.from.has_value()) {
      b.from->first = names.Of(b.from->first);
    }
    if (b.from.has_value() && b.from->first < 0) {
      b.from.reset();
    }
  }
  RenameDebts(stored, names);
  RenameDebts(unfreed, names);
  NoteLost(*this, names);
  widths = RenamedWidths(*this, names);
  cells = std::move(renamed);
  bases = std::move(kept);
  next = static_cast<int>(names.reached().size());
}

std::string PathState::Key() const {
  std::string key;
  for (const PathFrame &f : frames) {
    for (const auto &[var, base] : f.locals) {
      absl::StrAppend(&key, absl::Hex(reinterpret_cast<uintptr_t>(var)), ":",
                      base, ";");
    }
    for (const auto &[e, v] : f.values) {
      absl::StrAppend(&key, absl::Hex(reinterpret_cast<uintptr_t>(e)), "=",
                      TextOf(v));
    }
    absl::StrAppend(&key, "/", TextOf(f.returned));
  }
  for (const auto &[id, b] : bases) {
    absl::StrAppend(&key, id, ":", TextOf(b));
  }
  for (const auto &[cell, v] : cells) {
    absl::StrAppend(&key, cell.first, "+", cell.second, "=", TextOf(v));
  }
  for (const auto &[cell, bits] : widths) {
    absl::StrAppend(&key, cell.first, "+", cell.second, ":", bits, ";");
  }
  absl::StrAppend(&key, absl::StrJoin(copied, ","), TextOf(stored),
                  TextOf(unfreed), BitsOf({gave, filed, closed}));
  return key;
}

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/end_open.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/algorithm/container.h"
#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"

namespace dcfs {
namespace {

constexpr std::string_view kWhere = "fs/fuse/file.c:fuse_io_free";

// Whether `refusal` is the one of end_open.h; fuse_direct_io is
// fuse_do_direct_io from 7.3 on.
bool IsOfKvec(const std::pair<std::string, std::string> &refusal) {
  return refusal.first == kWhere &&
         absl::StartsWith(refusal.second, "frees object after async send") &&
         absl::StrContains(refusal.second, "direct_io");
}

}  // namespace

std::optional<std::string> OpenOn32Bits(
    std::string_view kernel, std::span<clang::ASTContext *const> units,
    absl::btree_set<std::pair<std::string, std::string>> &refusals) {
  constexpr unsigned kBits = 32;
  if (absl::c_none_of(units, [](const clang::ASTContext *unit) {
        return unit->getTypeSize(unit->VoidPtrTy) == kBits;
      })) {
    return std::nullopt;
  }
  if (refusals.size() != 1 || !IsOfKvec(*refusals.begin())) {
    refusals.insert({std::string(kWhere),
                     "is open on 32 bits (end_open.h) for a cause that is not "
                     "there, or not alone"});
    return std::nullopt;
  }
  refusals.clear();
  return absl::StrCat(
      kernel, " end ", kWhere,
      " | OPEN on 32 bits: may run after it is freed: fuse_get_user_pages takes "
      "as many bytes as a kvec has, up to max_read, so that what "
      "fuse_async_req_send returns may be negative");
}

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "proofs/init_answer_text.h"

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/releases.h"

namespace dcfs {
namespace {

constexpr std::string_view kAnswer = "fuse_init_out.";

// A limit of the answer that is 0 where the kernel is to keep its own.
struct Limit {
  std::string_view field;
  std::string_view function;
};
constexpr auto kLimits =
    std::to_array<Limit>({{.field = "fuse_init_out.congestion_threshold",
                           .function = "IsCongestionThresholdTakenByAnyKernel"},
                          {.field = "fuse_init_out.max_background",
                           .function = "IsMaxBackgroundTakenByAnyKernel"},
                          {.field = "fuse_init_out.request_timeout",
                           .function = "IsRequestTimeoutTakenByAnyKernel"}});

// `FIELD=VALUE | if (L && ...) || (...)`: for an answer that makes each literal
// of one of `when` true.
struct Store {
  std::string_view what;
  std::vector<std::vector<std::string_view>> when;
};

absl::StatusOr<Store> StoreOf(std::string_view row) {
  constexpr std::string_view kOr = ") || (";
  std::pair<std::string_view, std::string_view> of_function =
      absl::StrSplit(row, absl::MaxSplits(" | ", 1));
  Store store;
  store.what = of_function.second;
  if (absl::ConsumeSuffix(&store.what, " | always")) {
    store.when.emplace_back();
    return store;
  }
  std::pair<std::string_view, std::string_view> parts =
      absl::StrSplit(store.what, absl::MaxSplits(" | if ", 1));
  store.what = parts.first;
  std::string_view when = parts.second;
  if (when.empty() || !absl::StrContains(store.what, '=')) {
    return InvalidArgumentErrorBuilder()
           << "a row of an INIT's answer this cannot read: " << row;
  }
  if (absl::StrContains(when, kOr)) {
    absl::ConsumePrefix(&when, "(");
    absl::ConsumeSuffix(&when, ")");
  }
  for (std::string_view all : absl::StrSplit(when, kOr)) {
    store.when.push_back(absl::StrSplit(all, " && "));
  }
  return store;
}

bool IsFlag(std::string_view word) {
  return absl::StartsWith(word, "FUSE_") &&
         absl::c_all_of(word, [](unsigned char c) {
           return absl::ascii_isupper(c) || absl::ascii_isdigit(c) || c == '_';
         });
}

// A side of a comparison that the answer alone decides, as C++, or "".
std::string OperandInCpp(std::string_view word) {
  if (absl::ConsumePrefix(&word, kAnswer)) return absl::StrCat("out.", word);
  if (word == "FUSE_KERNEL_VERSION" ||
      absl::c_all_of(word,
                     [](unsigned char c) { return absl::ascii_isdigit(c); })) {
    return std::string(word);
  }
  return "";
}

// `literal` as C++, or "" for one that the answer alone does not decide.
std::string LiteralInCpp(std::string_view literal) {
  constexpr auto kComparisons =
      std::to_array<std::string_view>({"==", "!=", "<", "<=", ">", ">="});
  constexpr size_t kComparison = 3;  // its words
  std::vector<std::string_view> words = absl::StrSplit(literal, ' ');
  if (words.size() == kComparison) {
    std::string left = OperandInCpp(words[0]);
    std::string right = OperandInCpp(words[2]);
    bool known = !left.empty() && !right.empty() &&
                 absl::c_linear_search(kComparisons, words[1]);
    return known ? absl::StrCat(left, " ", words[1], " ", right) : "";
  }
  bool has = !absl::ConsumePrefix(&literal, "!");
  std::string_view is = has ? "!=" : "==";
  if (IsFlag(literal)) {
    return absl::StrCat("(", has ? "FlagsIn" : "FlagsTakenOf", "(out) & ",
                        literal, ") ", is, " 0");
  }
  if (words.size() == 1 && absl::ConsumePrefix(&literal, kAnswer)) {
    return absl::StrCat("out.", literal, " ", is, " 0");
  }
  return "";
}

using Ways = absl::btree_set<std::string>;

// Adds the answer of `all`, unless the request failed and there is none.
void AddWay(const std::vector<std::string_view> &all, Ways &ways) {
  if (absl::c_linear_search(all, "error")) return;
  std::vector<std::string> known;
  for (std::string_view literal : all) {
    std::string text = LiteralInCpp(literal);
    if (!text.empty()) known.push_back(std::move(text));
  }
  ways.insert(known.empty() ? "true" : absl::StrJoin(known, " && "));
}

Ways RefusedIn(const std::vector<Store> &stores) {
  Ways refused;
  for (const Store &store : stores) {
    if (store.what != "fuse_conn.conn_error=1") continue;
    for (const auto &all : store.when) AddWay(all, refused);
  }
  return refused;
}

// Where the kernel stores the limit, or stores something because there is one.
Ways TakenIn(const std::vector<Store> &stores, std::string_view limit) {
  Ways taken;
  for (const Store &store : stores) {
    bool has_limit = absl::StrContains(store.what, limit);
    for (const auto &all : store.when) {
      if (has_limit || absl::c_linear_search(all, limit)) AddWay(all, taken);
    }
  }
  return taken;
}

absl::StatusOr<std::vector<Store>> StoresOf(const ReleaseTable &table) {
  std::vector<Store> stores;
  for (std::string_view row : table.rows) {
    if (!absl::ConsumePrefix(&row, "init sets ")) continue;
    ASSIGN_OR_RETURN(Store store, StoreOf(row));
    stores.push_back(std::move(store));
  }
  return stores;
}

// The functions of the header, each with its ways of every release.
struct Header {
  Ways refused;
  std::array<Ways, kLimits.size()> taken;
};

absl::Status AddRelease(const ReleaseTable &table, Header &header) {
  ASSIGN_OR_RETURN(std::vector<Store> stores, StoresOf(table));
  Ways refused = RefusedIn(stores);
  if (refused.empty()) {
    return InvalidArgumentErrorBuilder()
           << Name(table.releases.front()) << " refuses no answer to an INIT";
  }
  header.refused.merge(refused);
  for (size_t i = 0; i < kLimits.size(); ++i) {
    Ways taken = TakenIn(stores, kLimits[i].field);
    if (taken.empty()) {
      return InvalidArgumentErrorBuilder()
             << Name(table.releases.front()) << " never takes "
             << kLimits[i].field;
    }
    header.taken[i].merge(taken);
  }
  return absl::OkStatus();
}

std::string Function(std::string_view name, const Ways &ways) {
  return absl::StrCat("inline bool ", name,
                      "(const fuse_init_out &out) {\n  return (",
                      absl::StrJoin(ways, ") ||\n         ("), ");\n}\n\n");
}

}  // namespace

absl::StatusOr<std::string> InitAnswerHeader(
    std::span<const ReleaseTable> tables) {
  if (tables.empty()) {
    return InvalidArgumentErrorBuilder() << "the table has no kernel";
  }
  Header header;
  for (const ReleaseTable &table : tables) {
    RETURN_IF_ERROR(AddRelease(table, header));
  }
  std::string text = R"(// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Generated by table_header_gen from kernel/extract: do not edit.
//
// What a kernel asks of itself before it refuses an answer or takes a limit is
// not here: each of these holds if some state of some kernel may do it.
#ifndef PROOFS_INIT_ANSWER_H_
#define PROOFS_INIT_ANSWER_H_

#include <linux/fuse.h>

#include <cstdint>

namespace dcfs {

inline uint64_t FlagsIn(const fuse_init_out &out) {
  constexpr int kUpper = 32;  // where flags2 begins
  return out.flags | (uint64_t{out.flags2} << kUpper);
}

// A kernel takes flags2 only with FUSE_INIT_EXT. A flag that an answer must not
// have is asked of these, and one that it must have of FlagsIn: each way more
// answers are refused, and not fewer.
inline uint64_t FlagsTakenOf(const fuse_init_out &out) {
  return (out.flags & FUSE_INIT_EXT) != 0 ? FlagsIn(out) : out.flags;
}

// The connection has an error, and nothing is sent after it.
)";
  absl::StrAppend(
      &text, Function("IsInitRefusedByAnyKernel", header.refused),
      "// The kernel makes something of the limit in the answer.\n");
  for (size_t i = 0; i < kLimits.size(); ++i) {
    absl::StrAppend(&text, Function(kLimits[i].function, header.taken[i]));
  }
  absl::StrAppend(&text, R"(}  // namespace dcfs

#endif  // PROOFS_INIT_ANSWER_H_
)");
  return text;
}

}  // namespace dcfs

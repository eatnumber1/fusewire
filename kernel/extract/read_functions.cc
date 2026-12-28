// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/read_functions.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/inputs.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"

namespace dcfs {
namespace {

// Whether `line` names the function `name` before a `(`.
bool Names(std::string_view line, std::string_view name) {
  std::string call = absl::StrCat(name, "(");
  size_t at = line.find(call);
  return at != std::string_view::npos &&
         (at == 0 ||
          (!absl::ascii_isalnum(static_cast<unsigned char>(line[at - 1])) &&
           line[at - 1] != '_'));
}

// Whether `line` may be the first of a definition: it has code at its start.
bool StartsCode(std::string_view line) {
  return !line.empty() &&
         (absl::ascii_isalpha(static_cast<unsigned char>(line[0])) ||
          line[0] == '_');
}

// Whether `line` is the first of the macro `name`'s definition.
bool DefinesMacro(std::string_view line, std::string_view name) {
  if (!absl::ConsumePrefix(&line, "#define ") ||
      !absl::ConsumePrefix(&line, name)) {
    return false;
  }
  return line.empty() ||
         (line[0] != '_' &&
          !absl::ascii_isalnum(static_cast<unsigned char>(line[0])));
}

// The macro whose definition starts `lines`: that and what continues it.
std::string MacroAt(std::span<const std::string_view> lines) {
  size_t size = 1;
  while (size < lines.size() && absl::EndsWith(lines[size - 1], "\\")) {
    ++size;
  }
  return absl::StrJoin(lines.first(size), "\n");
}

// The function whose definition starts `lines`; empty when it is a declaration,
// which has a `;` before any body, or has no end.
std::string FunctionAt(std::span<const std::string_view> lines) {
  bool body = false;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (!body && absl::StrContains(lines[i], ';')) {
      return "";
    }
    body = body || absl::StartsWith(lines[i], "{");
    if (body && absl::StartsWith(lines[i], "}")) {
      return absl::StrJoin(lines.first(i + 1), "\n");
    }
  }
  return "";
}

std::string Digest(std::string_view text) {
  llvm::SHA256 hash;
  hash.update(llvm::StringRef(text));
  auto digest = hash.final();
  return absl::BytesToHexString(std::string(digest.begin(), digest.end()));
}

absl::StatusOr<ReadFunction> ParseDoes(std::string_view line,
                                       std::string_view does) {
  std::vector<std::string_view> words = absl::StrSplit(does, ' ');
  absl::btree_map<std::string_view, ReadFunction::Does> kinds = {
      {"out", ReadFunction::Does::kOut},
      {"in", ReadFunction::Does::kIn},
      {"pages", ReadFunction::Does::kPages},
      {"nothing", ReadFunction::Does::kNothing},
      {"copier", ReadFunction::Does::kCopier},
      {"inside", ReadFunction::Does::kInside},
      {"rule", ReadFunction::Does::kRule}};
  ReadFunction read;
  auto kind = kinds.find(words[0]);
  bool counted = words[0] == "out" || words[0] == "copier";
  unsigned bytes = 0;
  if (kind == kinds.end() || words.size() != (counted ? 2U : 1U) ||
      (counted && !absl::SimpleAtoi(words[1], &bytes))) {
    return InvalidArgumentErrorBuilder() << "what does it do: " << line;
  }
  read.does = kind->second;
  read.bytes = counted ? std::optional(bytes) : std::nullopt;
  return read;
}

// What the list says: each function a person read, and by its name the digests
// of the texts that were.
struct List {
  ReadFunctions functions = {};
  absl::btree_map<std::string, absl::btree_set<std::string>> digests = {};
};

absl::Status AddLine(std::string_view line, List &list) {
  std::string_view rest = line;
  if (absl::ConsumePrefix(&rest, "read ")) {
    std::vector<std::string> fields = absl::StrSplit(rest, " | ");
    constexpr size_t kFields = 4;  // `read NAME | DOES | FILE:FUNC | WORDS`
    if (fields.size() != kFields) {
      return InvalidArgumentErrorBuilder()
             << "not `read NAME | DOES | FILE:FUNC | WORDS`: " << line;
    }
    ASSIGN_OR_RETURN(ReadFunction read, ParseDoes(line, fields[1]));
    read.sources = absl::StrSplit(fields[2], ' ');
    read.words = fields.back();
    list.functions[fields[0]] = std::move(read);
    return absl::OkStatus();
  }
  std::vector<std::string> words = absl::StrSplit(line, ' ');
  constexpr size_t kWords = 3;  // `digest NAME DIGEST`
  if (words.size() != kWords || words[0] != "digest") {
    return InvalidArgumentErrorBuilder()
           << "not `digest NAME DIGEST`: " << line;
  }
  list.digests[words[1]].insert(words[2]);
  return absl::OkStatus();
}

using FileReader =
    absl::FunctionRef<absl::StatusOr<std::string>(const std::string &)>;

// The digest of the text of `sources`; empty when the kernel has none.
absl::StatusOr<std::string> DigestOf(const std::vector<std::string> &sources,
                                     FileReader file) {
  std::string text;
  for (std::string_view source : sources) {
    bool optional = absl::ConsumeSuffix(&source, "?");
    std::pair<std::string, std::string> where = absl::StrSplit(source, ':');
    absl::StatusOr<std::string> code = file(where.first);
    std::string definition =
        code.ok() ? DefinitionsOf(*code, where.second) : "";
    if (definition.empty() && !optional) {
      return NotFoundErrorBuilder() << "the kernel has no " << source;
    }
    absl::StrAppend(&text, definition, "\n");
  }
  return absl::StripAsciiWhitespace(text).empty() ? "" : Digest(text);
}

}  // namespace

std::string DefinitionsOf(std::string_view source, std::string_view name) {
  std::vector<std::string_view> lines = absl::StrSplit(source, '\n');
  std::string text;
  for (size_t i = 0; i < lines.size(); ++i) {
    std::span<const std::string_view> rest = std::span(lines).subspan(i);
    if (DefinesMacro(lines[i], name)) {
      absl::StrAppend(&text, MacroAt(rest), "\n");
    } else if (StartsCode(lines[i]) && Names(lines[i], name)) {
      absl::StrAppend(&text, FunctionAt(rest), "\n");
    }
  }
  return absl::StrJoin(
      absl::StrSplit(text, absl::ByAnyChar(" \t\n"), absl::SkipEmpty()), " ");
}

absl::StatusOr<ReadFunctions> ReadIn(
    std::string_view list,
    absl::FunctionRef<absl::StatusOr<std::string>(const std::string &)> file) {
  List read;
  for (const std::string &line : ListLines(list)) {
    RETURN_IF_ERROR(AddLine(line, read));
  }
  for (const auto &[name, digests] : read.digests) {
    if (!read.functions.contains(name)) {
      return InvalidArgumentErrorBuilder()
             << "no `read` line of `digest " << name << "`";
    }
  }
  std::vector<std::string> unread;
  ReadFunctions present;
  for (auto &[name, function] : read.functions) {
    ASSIGN_OR_RETURN(std::string digest, DigestOf(function.sources, file));
    // One that the kernel has no such function of is given by no caller. A rule
    // that is in no function is one that moved.
    if (digest.empty()) {
      if (function.does != ReadFunction::Does::kRule) continue;
      return NotFoundErrorBuilder()
             << "the kernel has no function of the rule " << name;
    }
    if (!read.digests[name].contains(digest)) {
      unread.push_back(absl::StrCat("digest ", name, " ", digest));
    }
    present.emplace(name, std::move(function));
  }
  if (!unread.empty()) {
    return FailedPreconditionErrorBuilder()
           << "functions that nobody has read as they are; read each as its "
           << "`read` line says (user_memory_read.txt, reply_rules_read.txt), "
           << "mend that line if it does something else, then write\n"
           << absl::StrJoin(unread, "\n");
  }
  return present;
}

}  // namespace dcfs

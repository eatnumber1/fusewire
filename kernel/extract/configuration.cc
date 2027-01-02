// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/configuration.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"
#include "kernel/extract/bundle.h"
#include "kernel/extract/gather.h"
#include "kernel/extract/inputs.h"

namespace dcfs {
namespace {

constexpr std::string_view kOption = "CONFIG_";
constexpr std::string_view kDefine = "#define ";
// What Kconfig puts after the name of an option that is built as a module.
constexpr std::string_view kModule = "_MODULE";
// What include/linux/kconfig.h makes of one in code that is built in.
constexpr std::string_view kOfModule =
    "is a module: 1 to IS_ENABLED and IS_MODULE, and not set to IS_REACHABLE, "
    "IS_BUILTIN and #ifdef";
// A file of every kernel's fs/fuse, and what its compile command has where it
// is of a module.
constexpr std::string_view kOfFuse = "fs/fuse/inode.c";
constexpr std::string_view kInModule = "-DMODULE";

bool IsOfName(char c) {
  return absl::ascii_isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// The options that `text` names.
absl::btree_set<std::string> NamedIn(std::string_view text) {
  absl::btree_set<std::string> names;
  for (size_t at = text.find(kOption); at != std::string_view::npos;
       at = text.find(kOption, at + 1)) {
    if (at > 0 && IsOfName(text[at - 1])) {
      continue;
    }
    size_t end = at;
    while (end < text.size() && IsOfName(text[end])) {
      ++end;
    }
    names.emplace(absl::StripSuffix(text.substr(at, end - at), kModule));
  }
  return names;
}

// What each option that is set is, of the header that defines them. A line that
// has one in another form than Kconfig writes is an error: it would be taken
// for not set.
absl::StatusOr<absl::btree_map<std::string, std::string>> SetIn(
    std::string_view header) {
  absl::btree_map<std::string, std::string> values;
  for (std::string_view line : absl::StrSplit(header, '\n')) {
    if (!absl::StrContains(line, kOption)) {
      continue;
    }
    std::string_view defined = line;
    bool is_defined = absl::ConsumePrefix(&defined, kDefine);
    auto [name, value] = std::pair<std::string_view, std::string_view>(
        absl::StrSplit(defined, absl::MaxSplits(' ', 1)));
    if (!is_defined || value.empty() || !absl::c_all_of(name, IsOfName)) {
      return UnimplementedErrorBuilder()
             << "what `" << line << "` sets in autoconf.h";
    }
    bool is_module = absl::ConsumeSuffix(&name, kModule);
    values[name] =
        is_module ? std::string(kOfModule) : absl::StrCat("is ", value);
  }
  return values;
}

}  // namespace

absl::StatusOr<std::vector<std::string>> ConfigurationRows(
    std::string_view kernel, const Files &files) {
  auto header =
      files.find(absl::StrCat(kBuildName, "/include/generated/autoconf.h"));
  if (header == files.end()) {
    return NotFoundErrorBuilder() << kernel << " has no autoconf.h";
  }
  auto log = files.find(kCommandsName);
  ASSIGN_OR_RETURN(
      std::vector<std::string> compile,
      CompileArguments(log == files.end() ? "" : log->second, kOfFuse));
  if (absl::c_linear_search(compile, kInModule)) {
    return FailedPreconditionErrorBuilder()
           << "fs/fuse of " << kernel << " is a module";
  }
  absl::btree_set<std::string> names;
  for (const auto &[path, text] : files) {
    if (absl::StartsWith(path, absl::StrCat(kSourceName, "/fs/fuse/"))) {
      names.merge(NamedIn(text));
    }
  }
  ASSIGN_OR_RETURN((absl::btree_map<std::string, std::string> values),
                   SetIn(header->second));
  std::vector<std::string> rows;
  rows.reserve(names.size());
  for (const std::string &name : names) {
    auto value = values.find(name);
    rows.push_back(
        absl::StrCat(kernel, " config ", name, " | ",
                     value == values.end() ? "is not set" : value->second));
  }
  return rows;
}

}  // namespace dcfs

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/releases.h"

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_map.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "bedrock/status.h"

namespace dcfs {
namespace {

using ::bedrock::InvalidArgumentErrorBuilder;

constexpr std::string_view kReleasesLine = "releases ";

// The ranges of `at`, places in `releases`, both in order and without a repeat.
std::string RangesOf(std::span<const size_t> at,
                     std::span<const Release> releases) {
  std::string ranges;
  size_t next = 0;
  while (next < at.size()) {
    size_t first = at[next];
    size_t last = first;
    for (++next; next < at.size() && at[next] == last + 1; ++next) {
      ++last;
    }
    absl::StrAppend(&ranges, ranges.empty() ? "" : ",", Name(releases[first]));
    if (last + 1 == releases.size()) {
      absl::StrAppend(&ranges, "-");
    } else if (last != first) {
      absl::StrAppend(&ranges, "-", Name(releases[last]));
    }
  }
  return ranges;
}

// The place in `releases` of the one that `name` names.
absl::StatusOr<size_t> PlaceOf(std::string_view name,
                               std::span<const Release> releases) {
  ASSIGN_OR_RETURN(Release release, ParseRelease(name));
  auto found = absl::c_lower_bound(releases, release);
  if (found == releases.end() || *found != release) {
    return InvalidArgumentErrorBuilder()
           << "no `releases` line has the release " << name;
  }
  return static_cast<size_t>(found - releases.begin());
}

// The places in `releases` that `ranges` names.
absl::StatusOr<std::vector<size_t>> PlacesIn(
    std::string_view ranges, std::span<const Release> releases) {
  std::vector<size_t> places;
  for (std::string_view range : absl::StrSplit(ranges, ',')) {
    std::vector<std::string_view> ends = absl::StrSplit(range, '-');
    ASSIGN_OR_RETURN(size_t first, PlaceOf(ends.front(), releases));
    size_t last = releases.size() - 1;
    if (!ends.back().empty()) {
      ASSIGN_OR_RETURN(last, PlaceOf(ends.back(), releases));
    }
    for (size_t at = first; at <= last; ++at) {
      places.push_back(at);
    }
  }
  // Out of order, twice, or not written as MergeTables does.
  if (absl::c_adjacent_find(places, std::greater_equal<>()) != places.end() ||
      RangesOf(places, releases) != ranges) {
    return InvalidArgumentErrorBuilder() << "no ranges of releases: " << ranges;
  }
  return places;
}

// The `releases` lines.
std::string ReleaseLines(std::span<const Release> releases) {
  std::string lines;
  const Release *before = nullptr;
  for (const Release &release : releases) {
    bool same_series = before != nullptr &&
                       before->version == release.version &&
                       before->minor == release.minor;
    if (!same_series) {
      absl::StrAppend(&lines, before == nullptr ? "" : "\n", "releases");
    }
    absl::StrAppend(&lines, " ", Name(release));
    before = &release;
  }
  return releases.empty() ? "" : absl::StrCat(lines, "\n");
}

// Adds the releases that `names`, of a `releases` line, names.
absl::Status AddReleases(std::string_view names,
                         std::vector<Release> &releases) {
  for (std::string_view name : absl::StrSplit(names, ' ')) {
    ASSIGN_OR_RETURN(Release release, ParseRelease(name));
    if (!releases.empty() && release <= releases.back()) {
      return InvalidArgumentErrorBuilder()
             << "the release " << name << " is not after the one before it";
    }
    releases.push_back(release);
  }
  return absl::OkStatus();
}

// The distinct ones of `rows`, which has those of each of `releases`.
std::vector<ReleaseTable> DistinctTables(
    std::span<const Release> releases,
    std::vector<std::vector<std::string>> rows) {
  std::vector<ReleaseTable> tables;
  for (size_t at = 0; at < releases.size(); ++at) {
    auto same = absl::c_find_if(tables, [&](const ReleaseTable &table) {
      return table.rows == rows[at];
    });
    if (same == tables.end()) {
      tables.push_back({.releases = {}, .rows = std::move(rows[at])});
      same = tables.end() - 1;
    }
    same->releases.push_back(releases[at]);
  }
  return tables;
}

}  // namespace

std::string Name(const Release &release) {
  std::string name = absl::StrCat(release.version, ".", release.minor);
  if (release.patch != 0) {
    absl::StrAppend(&name, ".", release.patch);
  }
  return name;
}

absl::StatusOr<Release> ParseRelease(std::string_view name) {
  std::vector<std::string_view> parts = absl::StrSplit(name, '.');
  Release release;
  std::vector<int *> numbers = {&release.version, &release.minor,
                                &release.patch};
  bool read = parts.size() <= numbers.size();
  for (size_t i = 0; read && i < parts.size(); ++i) {
    read = absl::SimpleAtoi(parts[i], numbers[i]);
  }
  if (!read || Name(release) != name) {
    return InvalidArgumentErrorBuilder()
           << "no release of Linux, such as 6.14 or 6.14.11: `" << name << "`";
  }
  return release;
}

absl::StatusOr<std::string> MergeTables(std::span<const ReleaseTable> tables) {
  absl::btree_map<Release, const ReleaseTable *> table_of;
  for (const ReleaseTable &table : tables) {
    for (const Release &release : table.releases) {
      if (!table_of.emplace(release, &table).second) {
        return InvalidArgumentErrorBuilder()
               << "two tables of the release " << Name(release);
      }
    }
  }
  std::vector<Release> releases;
  // Of each row, and of the second of a table's equal ones apart, the places in
  // `releases` that have it.
  absl::btree_map<std::pair<std::string_view, int>, std::vector<size_t>> places;
  for (const auto &[release, table] : table_of) {
    absl::btree_map<std::string_view, int> times;
    for (const std::string &row : table->rows) {
      places[{row, times[row]++}].push_back(releases.size());
    }
    releases.push_back(release);
  }
  std::string file = ReleaseLines(releases);
  for (const auto &[row, at] : places) {
    absl::StrAppend(&file, RangesOf(at, releases), " ", row.first, "\n");
  }
  return file;
}

absl::StatusOr<std::vector<ReleaseTable>> SplitTables(std::string_view file) {
  std::vector<Release> releases;
  std::vector<std::vector<std::string>> rows;  // of each of `releases`
  bool has_rows = false;
  for (std::string_view line : absl::StrSplit(file, '\n', absl::SkipEmpty())) {
    if (line.starts_with('#')) {
      continue;
    }
    if (absl::ConsumePrefix(&line, kReleasesLine)) {
      if (has_rows) {  // a row's `A-` would not be each release after A
        return InvalidArgumentErrorBuilder()
               << "a `releases` line after a row: " << line;
      }
      RETURN_IF_ERROR(AddReleases(line, releases));
      rows.resize(releases.size());
      continue;
    }
    has_rows = true;
    std::pair<std::string_view, std::string_view> parts =
        absl::StrSplit(line, absl::MaxSplits(' ', 1));
    ASSIGN_OR_RETURN(std::vector<size_t> places,
                     PlacesIn(parts.first, releases));
    for (size_t at : places) {
      rows[at].emplace_back(parts.second);
    }
  }
  return DistinctTables(releases, std::move(rows));
}

absl::StatusOr<std::string> RowsOfEachTable(std::string_view file) {
  ASSIGN_OR_RETURN(std::vector<ReleaseTable> tables, SplitTables(file));
  std::string text;
  for (const ReleaseTable &table : tables) {
    std::string first = Name(table.releases.front());
    for (const std::string &row : table.rows) {
      absl::StrAppend(&text, first, " ", row, "\n");
    }
  }
  return text;
}

}  // namespace dcfs

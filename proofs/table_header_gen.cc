// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Writes row_shapes.h from the table (kernel/extract/table.txt), by
// the *_text.h beside this, natively: the proofs include the shapes of the
// requests and the rules of an answer, type none by hand and never run the
// parser (crux-llvm cannot: it refuses its read of uninitialised padding).
// Exits nonzero if a derived row cannot be read. Arguments: a kind of kKinds,
// the table, the output file.
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "bedrock/span_of.h"
#include "bedrock/testonly/files.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/served.h"
#include "proofs/dirent_names_text.h"
#include "proofs/enosys_text.h"
#include "proofs/init_answer_text.h"
#include "proofs/reply_rules_text.h"
#include "proofs/row_shapes_text.h"

namespace {

constexpr size_t kArguments = 4;  // the program, KIND, the table, the output
constexpr size_t kKind = 1;
constexpr size_t kTable = 2;
constexpr size_t kOutput = 3;  // the last of kArguments
constexpr auto kKinds = std::to_array<std::string_view>(
    {"shapes", "rules", "names", "enosys", "init"});
constexpr int kBadRow = 1;
constexpr int kUsage = 2;

// Of what fusewire itself answers an INIT with.
absl::StatusOr<std::string> ShapesHeader(std::string_view file) {
  return dcfs::RowShapesHeader(file, {.minor = dcfs::kFuseProtocolMinor,
                                      .granted = dcfs::GrantedFlags()});
}

absl::StatusOr<std::string> HeaderOf(std::string_view kind,
                                     std::string_view file) {
  if (kind == "shapes") return ShapesHeader(file);
  if (kind == "names") return dcfs::DirentNamesHeader(file);
  if (kind == "enosys") return dcfs::AfterEnosysHeader(file);
  if (kind == "init") return dcfs::InitAnswerHeader(file);
  return dcfs::ReplyRulesHeader(file);
}

}  // namespace

int main(int argc, char *absl_nonnull *absl_nonnull argv) {
  std::span<char *absl_nonnull> args =
      dcfs::SpanOf(argv, static_cast<size_t>(argc));
  std::string_view kind = args.size() == kArguments ? args[kKind] : "";
  if (!absl::c_linear_search(kKinds, kind)) {
    absl::FPrintF(stderr, "usage: table_header_gen %s TABLE OUTPUT\n",
                  absl::StrJoin(kKinds, "|"));
    return kUsage;
  }
  absl::StatusOr<std::string> file = dcfs::ReadFileToString(args[kTable]);
  if (!file.ok()) {
    absl::FPrintF(stderr, "%s\n", file.status().ToString());
    return kUsage;
  }
  absl::StatusOr<std::string> header = HeaderOf(kind, *file);
  if (!header.ok()) {
    absl::FPrintF(stderr, "%s\n", header.status().ToString());
    return kBadRow;
  }
  absl::Status written = dcfs::WriteStringToFile(args[kOutput], *header);
  if (!written.ok()) {
    absl::FPrintF(stderr, "%s\n", written.ToString());
    return kUsage;
  }
  return 0;
}

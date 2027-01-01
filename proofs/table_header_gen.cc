// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Writes row_shapes.h from the table (kernel/extract/table.txt) and what other
// architectures have in its place (architectures.txt), by the *_text.h beside
// this, natively: the proofs include the shapes of the requests and the rules
// of an answer, type none by hand and never run the parser (crux-llvm cannot:
// it refuses its read of uninitialised padding). Exits nonzero if a derived row
// cannot be read. Arguments: a kind of kKinds, the two files, the output file.
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "bedrock/span_of.h"
#include "bedrock/testonly/files.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/served.h"
#include "kernel/extract/releases.h"
#include "proofs/dirent_names_text.h"
#include "proofs/enosys_text.h"
#include "proofs/fact_gaps.h"
#include "proofs/flag_words_text.h"
#include "proofs/init_answer_text.h"
#include "proofs/interrupts_text.h"
#include "proofs/kernels.h"
#include "proofs/lookups_text.h"
#include "proofs/reply_rules_text.h"
#include "proofs/request_len_text.h"
#include "proofs/row_shapes_text.h"
#include "proofs/zero_fields_text.h"

namespace {

// The program, KIND, the table, the other architectures, the output.
constexpr size_t kArguments = 5;
constexpr size_t kKind = 1;
constexpr size_t kTable = 2;
constexpr size_t kArchitectures = 3;  // after kTable
constexpr size_t kOutput = 4;         // the last of kArguments
constexpr auto kKinds = std::to_array<std::string_view>(
    {"shapes", "rules", "names", "enosys", "init", "lookups", "len",
     "interrupts", "zeros", "flags"});
constexpr int kBadRow = 1;
constexpr int kUsage = 2;

// Of what fusewire itself answers an INIT with.
absl::StatusOr<std::string> ShapesHeader(
    std::span<const dcfs::ReleaseTable> tables) {
  return dcfs::RowShapesHeader(tables, {.minor = dcfs::kFuseProtocolMinor,
                                        .granted = dcfs::GrantedFlags()});
}

absl::StatusOr<std::string> HeaderOf(std::string_view kind,
                                     std::string_view table,
                                     std::string_view architectures) {
  ASSIGN_OR_RETURN(std::vector<dcfs::ReleaseTable> kernels,
                   dcfs::KernelsOf(table, architectures));
  ASSIGN_OR_RETURN(std::vector<dcfs::ReleaseTable> tables,
                   dcfs::TablesOfFact(kind, std::move(kernels)));
  if (kind == "shapes") return ShapesHeader(tables);
  if (kind == "names") return dcfs::DirentNamesHeader(tables);
  if (kind == "enosys") return dcfs::AfterEnosysHeader(tables);
  if (kind == "init") return dcfs::InitAnswerHeader(tables);
  if (kind == "interrupts") return dcfs::KernelInterruptsModule(tables);
  if (kind == "len") return dcfs::RequestLenHeader(tables);
  if (kind == "lookups") return dcfs::KernelLookupsModule(tables);
  if (kind == "flags") {
    return dcfs::FlagWordsHeader(tables, dcfs::GrantedFlags());
  }
  if (kind == "zeros") return dcfs::ZeroFieldsHeader(tables);
  return dcfs::ReplyRulesHeader(tables);
}

}  // namespace

int main(int argc, char *absl_nonnull *absl_nonnull argv) {
  std::span<char *absl_nonnull> args =
      dcfs::SpanOf(argv, static_cast<size_t>(argc));
  std::string_view kind = args.size() == kArguments ? args[kKind] : "";
  if (!absl::c_linear_search(kKinds, kind)) {
    absl::FPrintF(stderr,
                  "usage: table_header_gen %s TABLE ARCHITECTURES OUTPUT\n",
                  absl::StrJoin(kKinds, "|"));
    return kUsage;
  }
  absl::StatusOr<std::string> table = dcfs::ReadFileToString(args[kTable]);
  if (!table.ok()) {
    absl::FPrintF(stderr, "%s\n", table.status().ToString());
    return kUsage;
  }
  absl::StatusOr<std::string> architectures =
      dcfs::ReadFileToString(args[kArchitectures]);
  if (!architectures.ok()) {
    absl::FPrintF(stderr, "%s\n", architectures.status().ToString());
    return kUsage;
  }
  absl::StatusOr<std::string> header = HeaderOf(kind, *table, *architectures);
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

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/written.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ParentMapContext.h"
#include "clang/AST/PrettyPrinter.h"
#include "clang/AST/Stmt.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "kernel/extract/kinds.h"
#include "kernel/extract/program.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::Expr;
using clang::SourceLocation;
using clang::SourceManager;
using clang::Stmt;

// The file that the line at `at` is of: that of a `# 1 "FILE"` before it.
std::string_view FileAt(SourceLocation at, const SourceManager &sm) {
  clang::PresumedLoc presumed = sm.getPresumedLoc(sm.getSpellingLoc(at));
  return presumed.isInvalid() ? std::string_view() : presumed.getFilename();
}

// Whether each architecture, or each .config, may have another `file`: the
// headers <asm/...>, what they are made of, and the .config's own.
bool IsOfTheArchitecture(std::string_view file) {
  return absl::StartsWith(file, "arch/") || absl::StrContains(file, "/arch/") ||
         absl::StrContains(file, "asm-generic/") ||
         absl::StrContains(file, "/asm/") ||
         absl::EndsWith(file, "generated/autoconf.h");
}

// Whether what `s` stands for has a token that such a file has, or names a
// function or a variable that one declares.
bool HasSuchPart(const Expr &e, const ASTContext &context) {
  const SourceManager &sm = context.getSourceManager();
  Statements parts;
  parts.TraverseStmt(&e);
  return absl::c_any_of(parts.all, [&](const Stmt *absl_nonnull s) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(s);
    return IsOfTheArchitecture(FileAt(s->getBeginLoc(), sm)) ||
           IsOfTheArchitecture(FileAt(s->getEndLoc(), sm)) ||
           (ref != nullptr &&
            IsOfTheArchitecture(FileAt(ref->getDecl()->getLocation(), sm)));
  });
}

// `tokens` where they are written, when all of them are of one argument of a
// macro, or of the argument that that is of.
clang::SourceRange PastArguments(clang::SourceRange tokens,
                                 const SourceManager &sm) {
  SourceLocation begin = tokens.getBegin();
  SourceLocation end = tokens.getEnd();
  while (sm.isMacroArgExpansion(begin) && sm.isMacroArgExpansion(end)) {
    begin = sm.getImmediateSpellingLoc(begin);
    end = sm.getImmediateSpellingLoc(end);
  }
  return {begin, end};
}

// The use of the macro that `tokens` is the whole expansion of; none where it
// is not all of one macro's.
std::optional<clang::SourceRange> UseOfMacro(clang::SourceRange tokens,
                                             const ASTContext &context) {
  const SourceManager &sm = context.getSourceManager();
  SourceLocation begin = tokens.getBegin();
  SourceLocation end = tokens.getEnd();
  if (!sm.isMacroBodyExpansion(begin) || !sm.isMacroBodyExpansion(end)) {
    return std::nullopt;
  }
  SourceLocation past = end.getLocWithOffset(
      static_cast<SourceLocation::IntTy>(clang::Lexer::MeasureTokenLength(
          sm.getSpellingLoc(end), sm, context.getLangOpts())));
  SourceLocation from;
  SourceLocation to;
  if (!sm.isAtStartOfImmediateMacroExpansion(begin, &from) ||
      !sm.isAtEndOfImmediateMacroExpansion(past, &to)) {
    return std::nullopt;
  }
  clang::SourceRange use(from, to);
  return sm.getImmediateExpansionRange(begin).getAsRange() == use &&
                 sm.getImmediateExpansionRange(end).getAsRange() == use
             ? std::optional(use)
             : std::nullopt;
}

// `e` with the parentheses that the macro it is of has around it.
const Expr &WithItsParentheses(const Expr &e, const ASTContext &context) {
  const Expr *at = &e;
  for (;;) {
    // Clang finds the parents when it is first asked, which changes it.
    auto parents =
        context.getTranslationUnitDecl()->getASTContext().getParents(*at);
    const auto *around =
        parents.empty() ? nullptr : parents[0].get<clang::ParenExpr>();
    if (around == nullptr || !around->getLParen().isMacroID()) {
      return *at;
    }
    at = around;
  }
}

// Whether `file` is of FUSE's own code.
bool IsOfFuse(std::string_view file) {
  return absl::StrContains(file, "fs/fuse/") ||
         absl::EndsWith(file, "uapi/linux/fuse.h");
}

// `e` as the use of the outermost macro, but one of FUSE's own, that it is the
// whole expansion of; empty for none.
std::string AsMacro(const Expr &e, const ASTContext &context) {
  const SourceManager &sm = context.getSourceManager();
  std::string text;
  clang::SourceRange at = PastArguments(e.getSourceRange(), sm);
  while (std::optional<clang::SourceRange> use = UseOfMacro(at, context)) {
    if (IsOfFuse(FileAt(at.getBegin(), sm))) {
      break;
    }
    text = clang::Lexer::getSourceText(clang::CharSourceRange::getTokenRange(
                                           sm.getSpellingLoc(use->getBegin()),
                                           sm.getSpellingLoc(use->getEnd())),
                                       sm, context.getLangOpts())
               .str();
    at = PastArguments(*use, sm);
  }
  return text;
}

// Prints what an architecture defines by its name, and notes the constants.
class KeepsNames final : public clang::PrinterHelper {
 public:
  explicit KeepsNames(const ASTContext &context) : context_(context) {}

  const Values &values() const { return values_; }

  bool handledStmt(Stmt *absl_nullable s, llvm::raw_ostream &out) override {
    const auto *e = llvm::dyn_cast_or_null<Expr>(s);
    if (e == nullptr || !e->getBeginLoc().isMacroID() ||
        !HasSuchPart(*e, context_)) {
      return false;
    }
    std::string macro = AsMacro(*e, context_);
    out << macro;
    Expr::EvalResult result;
    // One with arguments is the use of a macro, and no name of a constant.
    if (!macro.empty() && !absl::StrContains(macro, "(") &&
        e->EvaluateAsInt(result, context_)) {
      // The base in which a person reads a number.
      constexpr unsigned kDecimal = 10;
      values_.emplace(macro, llvm::toString(result.Val.getInt(), kDecimal));
    }
    return !macro.empty();
  }

 private:
  const ASTContext &context_;
  Values values_;
};

// `text` with one space for each run of spaces and line ends.
std::string OnOneLine(std::string_view text) {
  return absl::StrJoin(
      absl::StrSplit(text, absl::ByAnyChar(" \t\n"), absl::SkipEmpty()), " ");
}

// Adds the `#define ENAME NUMBER` lines of `header` to `names`, but for a
// number that has a name.
void AddErrors(std::string_view header,
               absl::btree_map<int64_t, std::string> &names) {
  for (std::string_view line : absl::StrSplit(header, '\n')) {
    std::vector<std::string_view> words =
        absl::StrSplit(line, absl::ByAnyChar(" \t"), absl::SkipEmpty());
    int64_t number = 0;
    if (words.size() > 2 && words[0] == "#define" &&
        absl::StartsWith(words[1], "E") &&
        absl::SimpleAtoi(words[2], &number)) {
      names.emplace(number, words[1]);
    }
  }
}

}  // namespace

ErrorNames::ErrorNames(std::span<ASTContext *const> units) {
  for (const ASTContext *unit : units) {
    const SourceManager &sm = unit->getSourceManager();
    for (auto it = sm.fileinfo_begin(); it != sm.fileinfo_end(); ++it) {
      std::string_view name = it->first.getName();
      if (std::optional<llvm::StringRef> text =
              it->second->getBufferDataIfLoaded();
          text.has_value() && (absl::EndsWith(name, "/errno.h") ||
                               absl::EndsWith(name, "/errno-base.h"))) {
        AddErrors(*text, names_);
      }
    }
  }
}

std::string ErrorNames::TextOf(int64_t n) const {
  // -1 is no error in readdir.c, and nothing else in fs/fuse returns -EPERM as
  // a number.
  auto name = names_.find(-n);
  return n == -1 || name == names_.end() ? absl::StrCat(n)
                                         : absl::StrCat("-", name->second);
}

void ErrorNames::AddNamed(const absl::btree_set<std::string> &rows,
                          Values &values) const {
  constexpr std::string_view kInName = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
  for (const std::string &row : rows) {
    // What is after each minus that a name comes after.
    for (std::string_view at : absl::StrSplit(row, "-E")) {
      std::string name =
          absl::StrCat("E", at.substr(0, at.find_first_not_of(kInName)));
      auto it = absl::c_find_if(
          names_, [&](const auto &each) { return each.second == name; });
      if (it != names_.end()) {
        values.emplace(name, absl::StrCat(it->first));
      }
    }
  }
}

void AddValues(const Expr &e, const ASTContext &context, Values &values) {
  const Expr &whole = WithItsParentheses(e, context);
  KeepsNames names(context);
  llvm::raw_null_ostream out;
  whole.printPretty(out, &names, clang::PrintingPolicy(context.getLangOpts()));
  values.insert(names.values().begin(), names.values().end());
}

bool IsInAnothersMacro(const Expr &e, const ASTContext &context) {
  const Expr &whole = WithItsParentheses(e, context);
  const SourceManager &sm = context.getSourceManager();
  clang::SourceRange at = PastArguments(whole.getSourceRange(), sm);
  while (std::optional<clang::SourceRange> use = UseOfMacro(at, context)) {
    at = PastArguments(*use, sm);
  }
  return at.getBegin().isMacroID() && at.getEnd().isMacroID() &&
         sm.getExpansionLoc(at.getBegin()) == sm.getExpansionLoc(at.getEnd()) &&
         !IsOfFuse(FileAt(at.getBegin(), sm));
}

std::string ConstantAs(const Expr &e, const ASTContext &context) {
  const Expr &whole = WithItsParentheses(e, context);
  const SourceManager &sm = context.getSourceManager();
  clang::SourceRange at = PastArguments(whole.getSourceRange(), sm);
  std::string name;
  while (std::optional<clang::SourceRange> use = UseOfMacro(at, context)) {
    // One with arguments is no name.
    if (use->getBegin() == use->getEnd()) {
      name = clang::Lexer::getSourceText(clang::CharSourceRange::getTokenRange(
                                             sm.getSpellingLoc(use->getBegin()),
                                             sm.getSpellingLoc(use->getEnd())),
                                         sm, context.getLangOpts())
                 .str();
    }
    at = PastArguments(*use, sm);
  }
  if (!name.empty()) {
    return name;
  }
  Expr::EvalResult result;
  bool made =
      at.getBegin().isMacroID() && at.getEnd().isMacroID() &&
      sm.getExpansionLoc(at.getBegin()) == sm.getExpansionLoc(at.getEnd()) &&
      e.EvaluateAsInt(result, context);
  return made ? absl::StrCat(result.Val.getInt().getExtValue())
              : SourceText(whole, context);
}

std::string WrittenAs(const Expr &e, const ASTContext &context) {
  const Expr &whole = WithItsParentheses(e, context);
  std::string written = SourceText(whole, context);
  Statements parts;
  parts.TraverseStmt(&whole);
  bool has_macro = false;
  for (const Stmt *s : parts.all) {
    if (llvm::isa<clang::StmtExpr>(s)) {
      return absl::StrCat("`", written, "`");
    }
    has_macro = has_macro || s->getBeginLoc().isMacroID();
  }
  if (!has_macro || IsInAnothersMacro(whole, context)) {
    return absl::StrCat("`", written, "`");
  }
  std::string expanded;
  llvm::raw_string_ostream out(expanded);
  KeepsNames names(context);
  whole.printPretty(out, &names, clang::PrintingPolicy(context.getLangOpts()));
  expanded = OnOneLine(expanded);
  // The names min() and the like make are numbered over the unit.
  return expanded == written || absl::StrContains(expanded, "__UNIQUE_ID")
             ? absl::StrCat("`", written, "`")
             : absl::StrCat("`", written, "`, which is `", expanded, "`");
}

}  // namespace dcfs

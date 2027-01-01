// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/stand_ins.h"

#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/PrettyPrinter.h"
#include "clang/AST/Type.h"
#include "kernel/extract/program.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::ASTContext;
using clang::CallExpr;
using clang::Expr;
using clang::VarDecl;

constexpr std::string_view kCopy = "fuse_copy_one";
constexpr std::string_view kFind = "fuse_ilookup";
// What these do is nothing that a row reads.
constexpr std::string_view kQuiet[] = {"down_read", "fuse_copy_finish",
                                       "up_read"};

constexpr std::string_view kCopied = "claims_copied";
constexpr std::string_view kInode = "claims_inode";
constexpr std::string_view kIsFound = "claims_is_found";

// The local variable that `e` is the address of; null for anything else.
const VarDecl *absl_nullable AddressedBy(const Expr &e) {
  const auto *address =
      llvm::dyn_cast<clang::UnaryOperator>(e.IgnoreParenCasts());
  if (address == nullptr || address->getOpcode() != clang::UO_AddrOf) {
    return nullptr;
  }
  return NamedVariable(address->getSubExpr());
}

// The parameters of a predicate about a call of `f`: a0, a1, ... and `got`.
std::vector<std::string> ParametersOf(const clang::FunctionDecl &f) {
  const ASTContext &context = f.getASTContext();
  std::vector<std::string> all;
  for (const clang::ParmVarDecl *one : f.parameters()) {
    all.push_back(
        Declared(one->getType(), absl::StrCat("a", all.size()), context));
  }
  all.push_back(Declared(f.getReturnType(), "got", context));
  return all;
}

}  // namespace

std::string Declared(clang::QualType type, std::string name,
                     const ASTContext &context) {
  type.getCanonicalType().getAsStringInternal(
      name, clang::PrintingPolicy(context.getLangOpts()));
  return name;
}

std::string Predicate(std::string_view name,
                      const std::vector<std::string> &parameters,
                      std::string_view value) {
  std::string head = absl::StrCat(
      "bool ", name, "(",
      parameters.empty() ? "void" : absl::StrJoin(parameters, ", "), ")");
  return absl::StrCat(head, "; ", head, " { return ", value, "; }");
}

const CallExpr *absl_nullable StandIns::CallIn(const Expr &e) {
  const auto *call = llvm::dyn_cast<CallExpr>(e.IgnoreParenImpCasts());
  const clang::FunctionDecl *callee =
      call == nullptr ? nullptr : call->getDirectCallee();
  if (callee == nullptr) {
    return nullptr;
  }
  std::string_view name = NameOf(callee);
  return name == kCopy || name == kFind || absl::c_contains(kQuiet, name)
             ? call
             : nullptr;
}

std::string_view StandIns::WhyNot(const CallExpr &call) const {
  std::string_view name = NameOf(call.getDirectCallee());
  if (name == kFind) {
    return absl::c_contains(globals_, kInode) ? "looks for one more" : "";
  }
  if (name != kCopy) {
    return "";
  }
  const VarDecl *var = AddressedBy(*call.getArg(1));
  Expr::EvalResult size;
  const ASTContext &context = f_.getASTContext();
  if (var == nullptr || !call.getArg(2)->EvaluateAsInt(size, context) ||
      size.Val.getInt() !=
          context.getTypeSizeInChars(var->getType()).getQuantity()) {
    return "copies what is no variable";
  }
  return absl::c_contains(globals_, kCopied) ? "copies once more" : "";
}

bool StandIns::Says(const CallExpr &call) const {
  std::string_view name = NameOf(call.getDirectCallee());
  return (name == kCopy && absl::c_contains(globals_, kCopied)) ||
         (name == kFind && absl::c_contains(globals_, kInode));
}

StandIns::Answer StandIns::Copy(const CallExpr &call) {
  const ASTContext &context = f_.getASTContext();
  const VarDecl *var = AddressedBy(*call.getArg(1));
  int64_t size = context.getTypeSizeInChars(var->getType()).getQuantity();
  std::string said = absl::StrCat(NameOf(&f_), "_said");
  // Constants: no call may change one, whatever it does.
  code_.push_back(absl::StrCat("extern const int ", kCopied, ";"));
  code_.push_back(absl::StrCat(
      "extern ", Declared(var->getType().withConst(), said, context), ";"));
  // Word by word: a predicate calls nothing.
  std::vector<std::string> same;
  int64_t left = size;
  for (auto [word, type] :
       {std::pair<int64_t, std::string_view>{8, "unsigned long long"},
        {4, "unsigned int"},
        {1, "unsigned char"}}) {
    int64_t at = (size - left) / word;
    for (; left >= word; left -= word, ++at) {
      same.push_back(absl::StrCat("((", type, " *)a1)[", at, "] == ((const ",
                                  type, " *)&", said, ")[", at, "]"));
    }
  }
  told_.push_back({.callee = call.getDirectCallee(),
                   .shared = absl::StrCat(NameOf(&f_), "_gives"),
                   .own = "_gives",
                   .value = absl::StrCat(
                       "got == ", kCopied, " && (got || a2 != sizeof(", said,
                       ") || (", absl::StrJoin(same, " && "), "))")});
  globals_.emplace_back(kCopied);
  globals_.push_back(said);
  return Answer{.returned = std::string(kCopied), .filled = var, .with = said};
}

StandIns::Answer StandIns::Find(const CallExpr &call) {
  const clang::FunctionDecl &callee = *call.getDirectCallee();
  const ASTContext &context = f_.getASTContext();
  clang::QualType type = callee.getReturnType()->getPointeeType();
  std::string found = absl::StrCat("(", kIsFound, " ? &", kInode, " : 0)");
  // No constant: the kernel writes to an inode that it has found.
  code_.push_back(absl::StrCat(
      "extern ", Declared(type, std::string(kInode), context), ";"));
  // Not a bool: the byte of one may be another than 0 and 1.
  code_.push_back(absl::StrCat("extern const unsigned int ", kIsFound, ";"));
  told_.push_back({.callee = &callee,
                   .shared = "claims_finds",
                   .own = "_finds",
                   .value = absl::StrCat("got == ", found)});
  globals_.emplace_back(kInode);
  globals_.emplace_back(kIsFound);
  Answer answer = {.returned = found};
  for (const Expr *argument : call.arguments()) {
    if (const VarDecl *var = AddressedBy(*argument)) {
      answer.changed.push_back(var);
    }
  }
  return answer;
}

StandIns::Answer StandIns::Call(const CallExpr &call) {
  std::string_view name = NameOf(call.getDirectCallee());
  if (name == kCopy) {
    return Copy(call);
  }
  if (name == kFind) {
    return Find(call);
  }
  trusted_.emplace(name);
  return {};
}

std::string StandIns::Read(const clang::ValueDecl &field, std::string text) {
  auto &reads = told_.back().reads;
  for (const auto &[read, with] : reads) {
    if (read == text) {
      return with;
    }
  }
  std::string with =
      absl::StrCat(NameOf(&f_), "_reads_", field.getNameAsString());
  // Another call, or another object, has another one.
  if (auto n =
          1 + absl::c_count_if(fields_,
                               [&](const clang::ValueDecl *absl_nonnull one) {
                                 return one->getName() == field.getName();
                               });
      n > 1) {
    absl::StrAppend(&with, "_", n);
  }
  fields_.push_back(&field);
  const ASTContext &context = f_.getASTContext();
  // Not a bool, as of claims_is_found.
  clang::QualType type = field.getType()->isBooleanType()
                             ? context.UnsignedIntTy
                             : field.getType().getUnqualifiedType();
  code_.push_back(
      absl::StrCat("extern ", Declared(type.withConst(), with, context), ";"));
  reads.emplace_back(std::move(text), with);
  return with;
}

std::vector<std::string> StandIns::Mine() const {
  std::vector<std::string> mine;
  for (const clang::ParmVarDecl *one : f_.parameters()) {
    mine.push_back(Declared(one->getType(),
                            absl::StrCat("my_", one->getNameAsString()),
                            f_.getASTContext()));
  }
  return mine;
}

std::string StandIns::PredicateOf(const Told &told,
                                  std::string_view row) const {
  std::vector<std::string> parameters = ParametersOf(*told.callee);
  if (!told.reads.empty()) {
    absl::c_move(Mine(), std::back_inserter(parameters));
  }
  std::string value = told.value;
  for (const auto &[read, with] : told.reads) {
    std::string is = absl::StrCat(read, " == ", with);
    // Where there is no inode, there is nothing to read.
    absl::StrAppend(&value, " && ",
                    absl::StrContains(read, kIsFound)
                        ? absl::StrCat("(!", kIsFound, " || ", is, ")")
                        : is);
  }
  return Predicate(NameIn(told, row), parameters, value);
}

std::vector<std::string> StandIns::Code(std::string_view name) const {
  if (globals_.empty()) {
    return {};
  }
  // An inode that is found is at no address that a null pointer has.
  std::vector<std::string> apart;
  if (absl::c_contains(globals_, kInode)) {
    apart.push_back(absl::StrCat("(unsigned long)&", kInode, " > 4095"));
  }
  for (const clang::ParmVarDecl *one : f_.parameters()) {
    std::string mine = absl::StrCat("my_", one->getNameAsString());
    clang::QualType type = one->getType();
    if (!type->isPointerType() || type->getPointeeType()->isIncompleteType()) {
      continue;
    }
    for (std::string_view global : globals_) {
      apart.push_back(
          absl::StrCat("(unsigned long)", mine, " - (unsigned long)&", global,
                       " >= sizeof(", global, ") && (unsigned long)&", global,
                       " - (unsigned long)", mine, " >= sizeof(*", mine, ")"));
    }
  }
  std::vector<std::string> code = code_;
  for (const Told &told : told_) {
    code.push_back(PredicateOf(told, name));
  }
  code.push_back(Predicate(absl::StrCat(name, "_apart"), Mine(),
                           apart.empty() ? "1" : absl::StrJoin(apart, " && ")));
  return code;
}

std::string StandIns::Granted(std::string_view name) const {
  absl::btree_set<std::string> all = trusted_;
  for (const Told &told : told_) {
    all.insert(absl::StrCat(NameOf(told.callee), " ", NameIn(told, name)));
  }
  if (all.empty()) {
    return "";
  }
  return absl::StrCat(
      " | trusts ", absl::StrJoin(all, ", "),
      globals_.empty() ? "" : absl::StrCat(" | requires ", name, "_apart"));
}

}  // namespace dcfs

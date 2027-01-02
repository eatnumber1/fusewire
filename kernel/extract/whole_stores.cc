// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kernel/extract/whole_stores.h"

#include <cstddef>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/OperationKinds.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/CFG.h"
#include "clang/Basic/SourceManager.h"
#include "kernel/extract/outcomes.h"
#include "kernel/extract/path_body.h"
#include "kernel/extract/program.h"
#include "kernel/extract/written.h"
#include "llvm/Support/Casting.h"

namespace dcfs {
namespace {

using clang::CFGBlock;
using clang::Expr;
using clang::Stmt;
using clang::VarDecl;

bool IsOfFuse(const clang::RecordDecl &record,
              const clang::ASTContext &context) {
  std::string_view file = context.getSourceManager()
                              .getPresumedLoc(record.getLocation())
                              .getFilename();
  return absl::StrContains(file, "fs/fuse/") ||
         absl::EndsWith(file, "include/uapi/linux/fuse.h");
}

bool CopiesIn(const clang::FunctionDecl &f) {
  return absl::StrContains(NameOf(&f), "from_user");
}

// The argument of `f` that it copies the server's memory to: the first of
// copy_from_user and its like, and what another function gives to one of those
// as it was given it, as copy_header_from_ring does; none where it does not.
std::optional<unsigned> CopiedTo(const clang::FunctionDecl &f) {
  const clang::FunctionDecl *body = nullptr;
  if (CopiesIn(f)) {
    return 0;
  }
  if (!f.hasBody(body)) {
    return std::nullopt;
  }
  Statements all;
  all.TraverseStmt(body->getBody());
  for (const Stmt *absl_nonnull s : all.all) {
    const clang::FunctionDecl *callee = CalleeOf(s);
    if (callee == nullptr || !CopiesIn(*callee)) {
      continue;
    }
    const auto *to = llvm::dyn_cast_or_null<clang::ParmVarDecl>(NamedVariable(
        llvm::cast<clang::CallExpr>(s)->getArg(0)->IgnoreParenCasts()));
    if (to != nullptr) {
      return to->getFunctionScopeIndex();
    }
  }
  return std::nullopt;
}

// Whether `to` is a struct of fs/fuse or of its messages that is in no variable
// of its own.
bool IsKept(const Expr &to, const clang::ASTContext &context) {
  const clang::RecordDecl *record = to.getType()->getAsRecordDecl();
  return record != nullptr && NamedVariable(&to) == nullptr &&
         IsOfFuse(*record, context);
}

// The variables that `s` names, in order.
std::vector<const VarDecl *> VariablesIn(const Stmt &s) {
  Statements parts;
  parts.TraverseStmt(const_cast<Stmt *>(&s));
  std::vector<const VarDecl *> vars;
  for (const Stmt *absl_nonnull one : parts.all) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(one);
    if (ref != nullptr && llvm::isa<VarDecl>(ref->getDecl())) {
      vars.push_back(llvm::cast<VarDecl>(ref->getDecl()));
    }
  }
  return vars;
}

// Whether `a` and `b` are written alike, of the same variables: one in a block
// may have the name of another outside it.
bool IsSame(const Expr &a, const Expr &b, const clang::ASTContext &context) {
  return WrittenAs(a, context) == WrittenAs(b, context) &&
         VariablesIn(a) == VariablesIn(b);
}

// Whether `condition` asks for the `field` of the struct that is at `from`.
bool AsksFor(const Expr &condition, const clang::FieldDecl &field,
             const Expr &from, const clang::ASTContext &context) {
  Statements parts;
  parts.TraverseStmt(const_cast<Expr *>(&condition));
  return absl::c_any_of(parts.all, [&](const Stmt *absl_nonnull s) {
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(s);
    return member != nullptr && FieldOf(member) == &field &&
           IsSame(*member->getBase()->IgnoreParenImpCasts(), from, context);
  });
}

// Whether `s` has a variable of `vars` in it.
bool Names(const Stmt &s, const absl::flat_hash_set<const VarDecl *> &vars) {
  return absl::c_any_of(VariablesIn(s), [&](const VarDecl *absl_nonnull var) {
    return vars.contains(var);
  });
}

// What `s` itself stores in, as it is written.
std::vector<const Expr *> TargetsIn(const Stmt &s) {
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(&s);
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(&s);
  if (assign != nullptr && assign->isAssignmentOp()) {
    return {assign->getLHS()};
  }
  if (unary != nullptr && unary->isIncrementDecrementOp()) {
    return {unary->getSubExpr()};
  }
  const auto *assembly = llvm::dyn_cast<clang::GCCAsmStmt>(&s);
  return assembly == nullptr
             ? std::vector<const Expr *>()
             : std::vector<const Expr *>(assembly->begin_outputs(),
                                         assembly->end_outputs());
}

// Whether `s` is the address of something.
bool IsAddress(const Stmt &s) {
  const auto *unary = llvm::dyn_cast<clang::UnaryOperator>(&s);
  return unary != nullptr && unary->getOpcode() == clang::UO_AddrOf;
}

// Where a struct is.
class Way {
 public:
  explicit Way(const Expr &to) {
    absl::c_copy(VariablesIn(to), std::inserter(vars_, vars_.end()));
    Statements parts;
    parts.TraverseStmt(const_cast<Expr *>(&to));
    goes_on_ = absl::c_any_of(parts.all, [](const Stmt *absl_nonnull s) {
      const auto *cast = llvm::dyn_cast<clang::ImplicitCastExpr>(s);
      if (cast == nullptr || cast->getCastKind() != clang::CK_LValueToRValue) {
        return false;
      }
      const VarDecl *var = NamedVariable(cast->getSubExpr());
      return var == nullptr || !var->hasLocalStorage();
    });
  }

  // Whether `s` may change it, so that it leads to another struct: a store in
  // a variable of it, or whoever is given the address of that; and where it
  // goes through a field or what every function has, any function, and any
  // store but one in a variable.
  bool MayChange(const Stmt &s) const {
    return (goes_on_ && llvm::isa<clang::CallExpr>(s)) ||
           absl::c_any_of(TargetsIn(s),
                          [&](const Expr *absl_nonnull to) {
                            const VarDecl *var = NamedVariable(to);
                            return var == nullptr ? goes_on_
                                                  : vars_.contains(var);
                          }) ||
           (IsAddress(s) &&
            vars_.contains(NamedVariable(
                llvm::cast<clang::UnaryOperator>(s).getSubExpr())));
  }

 private:
  absl::flat_hash_set<const VarDecl *> vars_;
  // Whether a pointer on it is in no variable of the function.
  bool goes_on_ = false;
};

// What is stored, and what may change it before that.
class Source {
 public:
  explicit Source(const Expr &from) {
    absl::c_copy(VariablesIn(from), std::inserter(vars_, vars_.end()));
    const VarDecl *var = NamedVariable(&from);
    is_own_ = var != nullptr && var->hasLocalStorage();
  }

  // Whether `f` keeps its address, and does not only give it to a function:
  // then a store by any pointer may change it.
  bool IsPointedTo(const FuseFunction &f) const {
    absl::flat_hash_set<const Stmt *> given;
    for (const Stmt *absl_nonnull s : f.stmts) {
      if (const auto *call = llvm::dyn_cast<clang::CallExpr>(s)) {
        for (const Expr *absl_nonnull one : call->arguments()) {
          given.insert(one->IgnoreParenCasts());
        }
      }
    }
    return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
      return IsAddress(*s) && !given.contains(s) && Names(*s, vars_);
    });
  }

  // Whether `s` may change it: a store in it, or a function that is given its
  // address. What is not in a variable of the function may be changed by any
  // function, and by any store but one in a variable.
  bool MayChange(const Stmt &s) const {
    return (IsAddress(s) && Names(s, vars_)) ||
           (!is_own_ && llvm::isa<clang::CallExpr>(s)) ||
           absl::c_any_of(TargetsIn(s), [&](const Expr *absl_nonnull to) {
             return Names(*to, vars_) ||
                    (!is_own_ && NamedVariable(to) == nullptr);
           });
  }

 private:
  absl::flat_hash_set<const VarDecl *> vars_;
  bool is_own_ = false;
};

// The ways through a function.
class Ways {
 public:
  using Blocks = absl::flat_hash_set<const CFGBlock *>;
  struct At {
    const CFGBlock *absl_nonnull block;
    size_t index;  // in `block`
  };

  explicit Ways(const FuseFunction &f) : cfg_(CfgOf(*f.decl)) {
    for (const CFGBlock *absl_nonnull block : *cfg_) {
      size_t index = 0;
      for (const clang::CFGElement &element : *block) {
        at_.try_emplace(element.castAs<clang::CFGStmt>().getStmt(),
                        At{.block = block, .index = index++});
      }
    }
  }

  // Whether `s` is run at all: what is in a sizeof is not.
  bool IsRun(const Stmt &s) const { return at_.contains(&s); }
  // Where `s` is, which is run.
  const At &Of(const Stmt &s) const { return at_.at(&s); }

  // The blocks that a path from the start of `start` comes to, which goes on
  // from no `end`.
  static Blocks From(const CFGBlock &start, const CFGBlock *absl_nullable end) {
    return Reached({&start}, end);
  }
  // The same of a path that has run `at`.
  static Blocks After(const At &at, const CFGBlock *absl_nullable end) {
    std::vector<const CFGBlock *> starts;
    AddNext(*at.block, std::nullopt, starts);
    return Reached(std::move(starts), end);
  }

  // Whether a path that has run `first` may come to `then`.
  static bool MayCome(const At &first, const At &then) {
    return IsLaterIn(first, then) || After(first, nullptr).contains(then.block);
  }
  // Whether each does, that ends.
  bool Comes(const At &first, const At &then) const {
    return IsLaterIn(first, then) ||
           !After(first, then.block).contains(&cfg_->getExit());
  }

  // What each path that comes to `at` was asked, and the answer.
  struct Answer {
    const CFGBlock *absl_nonnull asks;
    const CFGBlock *absl_nonnull next;  // where that answer leads
    Paths::Side side;
  };
  std::vector<Answer> AnswersAt(const At &at) const {
    std::vector<Answer> answers;
    for (const CFGBlock *absl_nonnull block : *cfg_) {
      const Expr *condition = block->getLastCondition();
      // The last thing that these run is no question of yes or no.
      if (condition == nullptr ||
          llvm::isa<clang::SwitchStmt, clang::GCCAsmStmt>(
              block->getTerminatorStmt())) {
        continue;
      }
      for (unsigned edge : {0U, 1U}) {
        const CFGBlock *next = NextOf(*block, edge);
        if (next != nullptr &&
            !Reached({&cfg_->getEntry()}, nullptr, block, edge)
                 .contains(at.block)) {
          answers.push_back(
              {.asks = block,
               .next = next,
               .side = {.condition = condition, .holds = edge == 0}});
        }
      }
    }
    return answers;
  }

  // Whether a path may change `source` while it is asked for `answer`, or after
  // that and before it comes to `at`, without being asked again.
  static bool ChangedSince(const Answer &answer, const At &at,
                           const Source &source) {
    bool again = After(at, answer.asks).contains(at.block);
    Statements parts;
    parts.TraverseStmt(const_cast<Expr *>(answer.side.condition));
    return absl::c_any_of(parts.all,
                          [&](const Stmt *absl_nonnull s) {
                            return source.MayChange(*s);
                          }) ||
           absl::c_any_of(
               From(*answer.next, answer.asks),
               [&](const CFGBlock *absl_nonnull block) {
                 return block != answer.asks &&
                        From(*block, answer.asks).contains(at.block) &&
                        Changes(*block,
                                block == at.block && !again ? at.index
                                                            : block->size(),
                                source);
               });
  }

 private:
  static bool IsLaterIn(const At &first, const At &then) {
    return first.block == then.block && first.index < then.index;
  }
  // Whether one of the first `count` of `block` may change `source`.
  static bool Changes(const CFGBlock &block, size_t count,
                      const Source &source) {
    for (size_t index = 0; index < count; ++index) {
      if (source.MayChange(*block[index].castAs<clang::CFGStmt>().getStmt())) {
        return true;
      }
    }
    return false;
  }
  // Adds those after `block`, but by the edge `skips`.
  static void AddNext(const CFGBlock &block, std::optional<unsigned> skips,
                      std::vector<const CFGBlock *> &next) {
    for (unsigned edge = 0; edge < block.succ_size(); ++edge) {
      const CFGBlock *one = NextOf(block, edge);
      if (one != nullptr && edge != skips) {
        next.push_back(one);
      }
    }
  }
  // Those from `work` on, which go on from no `end`, and not from `asks` by the
  // edge `skips`.
  static Blocks Reached(std::vector<const CFGBlock *> work,
                        const CFGBlock *absl_nullable end,
                        const CFGBlock *absl_nullable asks = nullptr,
                        unsigned skips = 0) {
    Blocks reached;
    while (!work.empty()) {
      const CFGBlock *block = work.back();
      work.pop_back();
      if (reached.insert(block).second && block != end) {
        AddNext(*block, block == asks ? std::optional(skips) : std::nullopt,
                work);
      }
    }
    return reached;
  }

  absl_nonnull std::unique_ptr<clang::CFG> cfg_;
  absl::flat_hash_map<const Stmt *, At> at_;
};

// Whether `call` is given the address of the struct that is at `to`.
bool IsGiven(const clang::CallExpr &call, const Expr &to,
             const clang::ASTContext &context) {
  return absl::c_any_of(call.arguments(), [&](const Expr *absl_nonnull one) {
    const Expr *given = AddressedBy(one->IgnoreParenCasts());
    return given != nullptr && IsSame(*given, to, context);
  });
}

}  // namespace

std::optional<Whole> WholeOf(const Stmt &s, const clang::ASTContext &context) {
  const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(&s);
  const auto *call = llvm::dyn_cast<clang::CallExpr>(&s);
  const clang::FunctionDecl *callee = CalleeOf(&s);
  if (assign != nullptr && assign->getOpcode() == clang::BO_Assign &&
      IsKept(*assign->getLHS(), context)) {
    const Expr *from = assign->getRHS()->IgnoreParenImpCasts();
    return Whole{.by = &s,
                 .to = assign->getLHS(),
                 .from = from,
                 .what = WrittenAs(*from, context)};
  }
  for (unsigned i = 0; callee != nullptr && i < call->getNumArgs(); ++i) {
    const Expr *to = AddressedBy(call->getArg(i)->IgnoreParenCasts());
    if (to != nullptr && IsKept(*to, context) && CopiedTo(*callee) == i) {
      return Whole{.by = &s,
                   .to = to,
                   .from = nullptr,
                   .what = absl::StrCat("what ", NameOf(callee), " copies")};
    }
  }
  return std::nullopt;
}

std::vector<Paths::Side> AskedBefore(const FuseFunction &f, const Whole &whole,
                                     const clang::FieldDecl &field) {
  if (whole.from == nullptr) {
    return {};
  }
  Source source(*whole.from);
  Ways ways(f);
  if (source.IsPointedTo(f)) {
    return {};
  }
  const Ways::At &at = ways.Of(*whole.by);
  std::vector<Paths::Side> asked;
  for (const Ways::Answer &answer : ways.AnswersAt(at)) {
    if (AsksFor(*answer.side.condition, field, *whole.from,
                f.decl->getASTContext()) &&
        !Ways::ChangedSince(answer, at, source)) {
      asked.push_back(answer.side);
    }
  }
  return asked;
}

std::vector<GivenTo> GivenAfter(const FuseFunction &f, const Whole &whole) {
  Ways ways(f);
  const Ways::At &stored = ways.Of(*whole.by);
  Way way(*whole.to);
  auto may_move_before = [&](const Ways::At &call) {
    return absl::c_any_of(f.stmts, [&](const Stmt *absl_nonnull s) {
      return ways.IsRun(*s) && way.MayChange(*s) &&
             Ways::MayCome(stored, ways.Of(*s)) &&
             Ways::MayCome(ways.Of(*s), call);
    });
  };
  std::vector<GivenTo> given;
  for (const Stmt *absl_nonnull s : f.stmts) {
    const auto *call = llvm::dyn_cast<clang::CallExpr>(s);
    if (call != nullptr && call != whole.by && ways.IsRun(*call) &&
        IsGiven(*call, *whole.to, f.decl->getASTContext()) &&
        Ways::MayCome(stored, ways.Of(*call))) {
      given.push_back({.call = call,
                       .always = ways.Comes(stored, ways.Of(*call)) &&
                                 !may_move_before(ways.Of(*call))});
    }
  }
  return given;
}

bool StoresParameter(const clang::FunctionDecl &f, unsigned index,
                     const clang::FieldDecl &field) {
  const clang::FunctionDecl *body = nullptr;
  if (!f.hasBody(body)) {
    return false;
  }
  const VarDecl *given = body->getParamDecl(index);
  Statements all;
  all.TraverseStmt(body->getBody());
  return absl::c_any_of(all.all, [&](const Stmt *absl_nonnull s) {
    const auto *assign = llvm::dyn_cast<clang::BinaryOperator>(s);
    if (assign == nullptr || assign->getOpcode() != clang::BO_Assign ||
        NameOfLvalue(assign->getLHS()) != NameOfField(&field)) {
      return false;
    }
    const Expr *value = assign->getRHS()->IgnoreParenImpCasts();
    return NamedVariable(value) == given &&
           absl::c_none_of(all.all, [&](const Stmt *absl_nonnull other) {
             return Source(*value).MayChange(*other);
           });
  });
}

}  // namespace dcfs

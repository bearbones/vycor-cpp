// Copyright (c) 2026 The vycor-cpp Authors
// Original author: Alex Mason
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "vycor/check/AllocatorMismatch.h"

#include "vycor/check/FactAst.h"
#include "vycor/check/GlobalIndex.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>

namespace vycor {

namespace {

// ---------------------------------------------------------------------------
// Families, as bits: what allocated a pointer, and what a release accepts.
// ---------------------------------------------------------------------------

enum Family : uint32_t {
  kMalloc = 1u << 0,
  kNew = 1u << 1,
  kNewArray = 1u << 2,
  kKmalloc = 1u << 3,
  kVmalloc = 1u << 4,
  kKvmalloc = 1u << 5,
  kUnknown = 1u << 31,
};

struct FamilyName {
  uint32_t bit;
  const char *allocation;
};

constexpr FamilyName kFamilyNames[] = {
    {kMalloc, "malloc"},   {kNew, "new"},         {kNewArray, "new[]"},
    {kKmalloc, "kmalloc"}, {kVmalloc, "vmalloc"}, {kKvmalloc, "kvmalloc"},
};

uint32_t allocationFamily(llvm::StringRef name) {
  name.consume_back("_noprof"); // what the kernel's macros of the name call
  if (isOneOf(name, {"malloc", "calloc", "realloc", "reallocarray", "strdup",
                     "strndup", "wcsdup", "aligned_alloc", "memalign",
                     "valloc"}))
    return kMalloc;
  if (isOneOf(name, {"kmalloc", "kzalloc", "kcalloc", "kmalloc_array",
                     "kstrdup", "kstrndup", "kmemdup", "krealloc",
                     "kmalloc_node", "kzalloc_node", "kasprintf",
                     "krealloc_array", "kmemdup_nul"}))
    return kKmalloc;
  if (isOneOf(name, {"vmalloc", "vzalloc", "vmalloc_user", "vcalloc",
                     "vmalloc_array", "vmalloc_node", "vzalloc_node"}))
    return kVmalloc;
  if (isOneOf(name, {"kvmalloc", "kvzalloc", "kvcalloc", "kvmalloc_array"}))
    return kKvmalloc;
  return 0;
}

struct Release {
  uint32_t accepts = 0;
  const char *name = "";
};

// The function's first argument is what it releases.
Release releaseFamily(llvm::StringRef name) {
  return llvm::StringSwitch<Release>(name)
      .Case("free", {kMalloc, "free"})
      .Case("realloc", {kMalloc, "realloc"})
      .Case("kfree", {kKmalloc, "kfree"})
      .Case("kfree_sensitive", {kKmalloc, "kfree_sensitive"})
      .Case("krealloc", {kKmalloc, "krealloc"})
      .Case("vfree", {kVmalloc, "vfree"})
      .Case("kvfree", {kKmalloc | kVmalloc | kKvmalloc, "kvfree"})
      .Default({});
}

std::string familyNames(uint32_t families) {
  std::string out;
  for (const FamilyName &family : kFamilyNames)
    if (families & family.bit) {
      if (!out.empty())
        out += " or ";
      out += family.allocation;
    }
  return out;
}

// ---------------------------------------------------------------------------
// The facts. A <node> is a string naming a place a pointer can be: "F" + a
// field's USR, "R" + a function's key (its result), "P<n>:" + a function's
// key (a parameter it releases).
//
//   Value    str node, num families, num n, n * str node, str where, str site
//              one value the node takes: families known on the spot
//              (kUnknown among them), and the nodes it can come from
//   Release  num accepts, str name, num families, num n, n * str node,
//            str shown, str scope, str callerName, str site
//   Hands    str node (a parameter), and a Release's num families ... :
//              the value is given to a function that may release it
//   Frees    str node (a parameter), num accepts, str name
//   Relays   str node (a parameter), str node (the callee's parameter)
//   MayRelay the same, under a condition on something else
// ---------------------------------------------------------------------------

enum RecordKind : uint32_t {
  kValue = 1,
  kRelease,
  kHands,
  kFrees,
  kRelays,
  kMayRelay,
};

struct Sources {
  uint32_t families = 0;
  std::set<std::string> nodes;
  void add(const Sources &other) {
    families |= other.families;
    nodes.insert(other.nodes.begin(), other.nodes.end());
  }
};

class Collector {
public:
  Collector(clang::ASTContext &context, FactWriter &out)
      : context_(context), names_(context), out_(out) {}

  void run() {
    forEachFunctionBody(context_, [&](const clang::FunctionDecl *fn) {
      const llvm::StringRef key = names_.key(fn);
      if (!key.empty() && visited_.insert(key).second)
        function(fn);
    });
    forEachInitializer(context_, [&](const clang::NamedDecl *at,
                                     const clang::Expr *init) {
      start(at, nullptr);
      forEachStmt(init, [&](const clang::Stmt *stmt) { read(stmt); });
    });
  }

private:
  static bool isObjectPointer(clang::QualType type) {
    return !type.isNull() && type->isPointerType() &&
           !type->isFunctionPointerType();
  }

  static llvm::StringRef plainName(const clang::FunctionDecl *fn) {
    const clang::IdentifierInfo *id = fn ? fn->getIdentifier() : nullptr;
    if (!id)
      return {};
    // malloc and std::malloc, not a method or another namespace's malloc.
    const clang::DeclContext *in = fn->getDeclContext()->getRedeclContext();
    if (!in->isTranslationUnit() && !in->isStdNamespace())
      return {};
    return id->getName();
  }

  std::string fieldNode(const clang::FieldDecl *field) {
    if (field->getParent()->isUnion())
      return {}; // another member stores to the same place
    const llvm::StringRef key = names_.key(field);
    return key.empty() ? std::string() : ("F" + key).str();
  }

  // ---- where a value comes from ---------------------------------------

  Sources unknown() const { return {kUnknown, {}}; }

  Sources sourcesOf(const clang::Expr *expr, unsigned depth = 0) {
    if (!expr || depth > 16)
      return unknown();
    if (expr->isNullPointerConstant(context_,
                                    clang::Expr::NPC_ValueDependentIsNotNull))
      return {};
    expr = stripCasts(expr);
    if (expr->isNullPointerConstant(context_,
                                    clang::Expr::NPC_ValueDependentIsNotNull))
      return {};
    if (const auto *made = llvm::dyn_cast<clang::CXXNewExpr>(expr)) {
      const clang::FunctionDecl *op = made->getOperatorNew();
      // Placement new, and a class's own allocator, are not the family.
      if (made->getNumPlacementArgs() != 0 || !op ||
          op->isCXXClassMember())
        return unknown();
      return {made->isArray() ? kNewArray : kNew, {}};
    }
    if (const auto *cond =
            llvm::dyn_cast<clang::AbstractConditionalOperator>(expr)) {
      Sources out = sourcesOf(cond->getTrueExpr(), depth + 1);
      out.add(sourcesOf(cond->getFalseExpr(), depth + 1));
      return out;
    }
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(expr)) {
      if (op->getOpcode() == clang::BO_Assign ||
          op->getOpcode() == clang::BO_Comma)
        return sourcesOf(op->getRHS(), depth + 1);
      return unknown();
    }
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(expr)) {
      const clang::FunctionDecl *callee = calleeOf(call);
      if (!callee)
        return unknown();
      const llvm::StringRef name = plainName(callee);
      if (const uint32_t family = allocationFamily(name))
        return {family, {}};
      if (name == "exchange" && call->getNumArgs() == 2)
        return sourcesOf(call->getArg(0), depth + 1);
      if (names_.inSystemHeader(callee->getLocation()) ||
          llvm::isa<clang::CXXMethodDecl>(callee))
        // A virtual method has other results than the declared one's.
        if (const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(callee);
            !method || method->isVirtual() ||
            names_.inSystemHeader(callee->getLocation()))
          return unknown();
      const llvm::StringRef key = names_.key(callee);
      if (key.empty())
        return unknown();
      return {0, {("R" + key).str()}};
    }
    if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(expr)) {
      const auto *field =
          llvm::dyn_cast<clang::FieldDecl>(member->getMemberDecl());
      const std::string node = field ? fieldNode(field) : std::string();
      return node.empty() ? unknown() : Sources{0, {node}};
    }
    if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr)) {
      const auto *var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl());
      if (!var || llvm::isa<clang::ParmVarDecl>(var) ||
          var->hasGlobalStorage() || var->getDeclContext() != fn_ ||
          unclear_.contains(var) || !visiting_.insert(var).second)
        return unknown();
      Sources out;
      auto it = values_.find(var);
      if (it == values_.end())
        out = unknown();
      else
        for (const clang::Expr *value : it->second)
          out.add(sourcesOf(value, depth + 1));
      visiting_.erase(var);
      return out;
    }
    return unknown();
  }

  // ---- functions ------------------------------------------------------

  void start(const clang::NamedDecl *at, const clang::FunctionDecl *fn) {
    at_ = at;
    fn_ = fn;
    values_.clear();
    unclear_.clear();
    changed_.clear();
    conditions_.clear();
  }

  // Whether a function that releases or passes on this parameter always
  // does, but for tests of the parameter itself: another one may say what
  // the memory is.
  bool always(const clang::Stmt *stmt, const clang::Expr *param) const {
    const clang::VarDecl *var = variableIn(stripCasts(param));
    bool always = true;
    const auto look = [&](const clang::Expr *condition) {
      if (!condition) {
        always = false;
        return;
      }
      forEachStmt(condition, [&](const clang::Stmt *inner) {
        if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(inner))
          always = always && ref->getDecl() == var;
        else if (llvm::isa<clang::CXXThisExpr>(inner))
          always = false;
      });
    };
    conditions_.around(stmt, look);
    for (const auto &[condition, at] : conditions_.tests())
      if (context_.getSourceManager().isBeforeInTranslationUnit(
              at, stmt->getBeginLoc()))
        look(condition);
    return always;
  }

  void function(const clang::FunctionDecl *fn) {
    start(fn, fn);
    forEachStmt(fn, [&](const clang::Stmt *stmt) {
      survey(stmt);
      conditions_.survey(stmt);
    });
    if (const auto *ctor = llvm::dyn_cast<clang::CXXConstructorDecl>(fn))
      for (const clang::CXXCtorInitializer *init : ctor->inits())
        if (const clang::FieldDecl *field = init->getMember();
            field && isObjectPointer(field->getType()))
          value(fieldNode(field), init->getInit());
    forEachStmt(fn, [&](const clang::Stmt *stmt) { read(stmt); });
  }

  // First pass: every value a local pointer takes, and which are out of
  // sight (their address taken, bound to a reference, changed in place).
  void survey(const clang::Stmt *stmt) {
    const auto local = [](const clang::Expr *expr) -> const clang::VarDecl * {
      const auto *ref =
          llvm::dyn_cast<clang::DeclRefExpr>(expr->IgnoreParens());
      return ref ? llvm::dyn_cast<clang::VarDecl>(ref->getDecl()) : nullptr;
    };
    if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt)) {
      for (const clang::Decl *decl : decls->decls())
        if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl)) {
          if (var->getType()->isReferenceType() && var->hasInit()) {
            if (const clang::VarDecl *bound = local(var->getInit()))
              unclear_.insert(bound);
          } else if (isObjectPointer(var->getType())) {
            // int *p; p = malloc(...): no value yet, not an unknown one.
            auto &values = values_[var];
            if (var->hasInit())
              values.push_back(var->getInit());
          }
        }
    } else if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      if (const clang::VarDecl *var =
              op->isAssignmentOp() ? local(op->getLHS()) : nullptr) {
        changed_.insert(var);
        if (op->getOpcode() == clang::BO_Assign)
          values_[var].push_back(op->getRHS());
        else
          unclear_.insert(var);
      }
    } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      if (op->isIncrementDecrementOp() || op->getOpcode() == clang::UO_AddrOf)
        if (const clang::VarDecl *var = local(op->getSubExpr())) {
          changed_.insert(var);
          unclear_.insert(var);
        }
    } else if (const auto *lambda = llvm::dyn_cast<clang::LambdaExpr>(stmt)) {
      for (const clang::LambdaCapture &capture : lambda->captures())
        if (capture.capturesVariable() &&
            capture.getCaptureKind() == clang::LCK_ByRef)
          if (const auto *var =
                  llvm::dyn_cast<clang::VarDecl>(capture.getCapturedVar())) {
            changed_.insert(var);
            unclear_.insert(var);
          }
    } else if (const auto *expr = llvm::dyn_cast<clang::Expr>(stmt)) {
      forEachReference(expr, [&](const clang::Expr *arg, llvm::StringRef) {
        if (const clang::VarDecl *var = local(arg)) {
          changed_.insert(var);
          unclear_.insert(var);
        }
      });
    }
  }

  // The arguments a call or a construction binds to non-const references.
  void forEachReference(
      const clang::Expr *expr,
      llvm::function_ref<void(const clang::Expr *, llvm::StringRef)> visit) {
    const clang::FunctionDecl *callee = nullptr;
    llvm::ArrayRef<const clang::Expr *> args;
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(expr)) {
      if ((callee = calleeOf(call)))
        args = argumentsOf(call, callee);
    } else if (const auto *made =
                   llvm::dyn_cast<clang::CXXConstructExpr>(expr)) {
      callee = made->getConstructor();
      args = {made->getArgs(), made->getNumArgs()};
    }
    if (!callee)
      return;
    const size_t count = std::min<size_t>(args.size(), callee->getNumParams());
    for (size_t i = 0; i < count; ++i) {
      const clang::QualType type = callee->getParamDecl(i)->getType();
      if (type->isLValueReferenceType() &&
          !type.getNonReferenceType().isConstQualified())
        visit(args[i], plainName(callee));
    }
  }

  void read(const clang::Stmt *stmt) {
    // Bound to a reference: the callee may store anything, except that a
    // swap or an exchange moves values between members of one kind.
    if (const auto *expr = llvm::dyn_cast<clang::Expr>(stmt))
      forEachReference(expr, [&](const clang::Expr *arg, llvm::StringRef to) {
        if (const clang::FieldDecl *field = pointerField(arg);
            field && to != "swap" && to != "exchange")
          value(fieldNode(field), nullptr);
      });
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      if (op->isAssignmentOp())
        if (const clang::FieldDecl *field = pointerField(op->getLHS()))
          value(fieldNode(field),
                op->getOpcode() == clang::BO_Assign ? op->getRHS() : nullptr);
    } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      // &x->buffer: something else may store to it.
      if (op->getOpcode() == clang::UO_AddrOf || op->isIncrementDecrementOp())
        if (const clang::FieldDecl *field = pointerField(op->getSubExpr()))
          value(fieldNode(field), nullptr);
    } else if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt)) {
      for (const clang::Decl *decl : decls->decls())
        if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl);
            var && var->hasInit() && var->getType()->isLValueReferenceType() &&
            !var->getType().getNonReferenceType().isConstQualified())
          if (const clang::FieldDecl *field = pointerField(var->getInit()))
            value(fieldNode(field), nullptr);
    } else if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(stmt)) {
      initializer(list);
    } else if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(stmt)) {
      if (!ret->getRetValue() || !fn_)
        return;
      if (isObjectPointer(fn_->getReturnType()))
        value(("R" + names_.key(fn_)).str(), ret->getRetValue());
      else if (fn_->getReturnType()->isReferenceType())
        if (const clang::FieldDecl *field = pointerField(ret->getRetValue()))
          value(fieldNode(field), nullptr); // T *&slot() { return p; }
    } else if (const auto *freed = llvm::dyn_cast<clang::CXXDeleteExpr>(stmt)) {
      const clang::FunctionDecl *op = freed->getOperatorDelete();
      if (op && !op->isCXXClassMember())
        release(freed->isArrayForm() ? Release{kNewArray, "delete[]"}
                                     : Release{kNew, "delete"},
                freed->getArgument(), freed);
    } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
      readCall(call);
    }
  }

  static const clang::FieldDecl *pointerField(const clang::Expr *expr) {
    const auto *member =
        llvm::dyn_cast<clang::MemberExpr>(expr->IgnoreParens());
    const auto *field =
        member ? llvm::dyn_cast<clang::FieldDecl>(member->getMemberDecl())
               : nullptr;
    return field && isObjectPointer(field->getType()) ? field : nullptr;
  }

  void initializer(const clang::InitListExpr *list) {
    if (const clang::InitListExpr *semantic = list->getSemanticForm())
      list = semantic;
    const auto *record = list->getType()->getAsRecordDecl();
    if (!record || record->isUnion())
      return;
    unsigned at = 0;
    if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record))
      at = cxx->getNumBases();
    for (const clang::FieldDecl *field : record->fields()) {
      if (field->isBitField() && !field->getDeclName())
        continue;
      if (at >= list->getNumInits())
        break;
      const clang::Expr *init = list->getInit(at++);
      if (isObjectPointer(field->getType()) &&
          !llvm::isa<clang::ImplicitValueInitExpr>(init))
        value(fieldNode(field), init);
    }
  }

  void put(const Sources &from) {
    out_.num(from.families);
    out_.num(from.nodes.size());
    for (const std::string &node : from.nodes)
      out_.str(node);
  }

  // `expr` null: a value nobody can see.
  void value(const std::string &node, const clang::Expr *expr) {
    if (node.empty() || node == "R")
      return;
    const Sources from = expr ? sourcesOf(expr) : unknown();
    if (from.families == 0 && from.nodes.empty())
      return; // null
    out_.num(kValue);
    out_.str(node);
    put(from);
    out_.str(at_->getQualifiedNameAsString());
    out_.str(expr ? names_.at(expr->getExprLoc()) : std::string());
  }

  std::string parameterNode(const clang::Expr *expr) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(stripCasts(expr));
    const auto *param =
        ref ? llvm::dyn_cast<clang::ParmVarDecl>(ref->getDecl()) : nullptr;
    if (!param || !fn_ || param->getDeclContext() != fn_ || changed_.contains(param))
      return {};
    return ("P" + llvm::Twine(param->getFunctionScopeIndex()) + ":" +
            names_.key(fn_))
        .str();
  }

  void event(const Sources &from, const clang::Expr *expr,
             clang::SourceLocation loc) {
    put(from);
    std::string text;
    llvm::raw_string_ostream os(text);
    stripCasts(expr)->printPretty(os, nullptr, context_.getPrintingPolicy());
    os.flush();
    std::replace(text.begin(), text.end(), '\n', ' ');
    if (text.size() > 60)
      text = text.substr(0, 57) + "...";
    out_.str(text);
    out_.str(reportScope(at_));
    out_.str(at_->getQualifiedNameAsString());
    out_.str(names_.at(loc));
  }

  // A release of memory allocated in the same expression tree is the
  // compiler's and the analyzer's to see; one of a parameter is a property
  // of the function.
  void release(const Release &what, const clang::Expr *expr,
               const clang::Expr *at) {
    if (const std::string node = parameterNode(expr); !node.empty()) {
      out_.num(kFrees);
      out_.str(node);
      out_.num(always(at, expr) ? what.accepts : 0); // 0: may, or may not
      out_.str(what.name);
      return;
    }
    const Sources from = sourcesOf(expr);
    if ((from.families & kUnknown) ||
        (from.families == 0 && from.nodes.empty()))
      return;
    out_.num(kRelease);
    out_.num(what.accepts);
    out_.str(what.name);
    event(from, expr, at->getBeginLoc());
  }

  void readCall(const clang::CallExpr *call) {
    const clang::FunctionDecl *callee = calleeOf(call);
    if (!callee)
      return;
    const llvm::StringRef name = plainName(callee);
    if (const Release what = releaseFamily(name);
        what.accepts && call->getNumArgs() > 0) {
      release(what, call->getArg(0), call);
      return;
    }
    if (names_.inSystemHeader(callee->getLocation()) || isDispatched(call))
      return;
    const llvm::StringRef key = names_.key(callee);
    const llvm::ArrayRef<const clang::Expr *> args = argumentsOf(call, callee);
    const size_t count = std::min<size_t>(args.size(), callee->getNumParams());
    for (unsigned i = 0; i < count; ++i) {
      const clang::Expr *arg = args[i];
      const clang::QualType type = callee->getParamDecl(i)->getType();
      if (key.empty() || !isObjectPointer(type))
        continue;
      const std::string to =
          ("P" + llvm::Twine(i) + ":" + key).str();
      if (const std::string node = parameterNode(arg); !node.empty()) {
        out_.num(always(call, arg) ? kRelays : kMayRelay);
        out_.str(node);
        out_.str(to);
        continue;
      }
      const Sources from = sourcesOf(arg);
      if ((from.families & kUnknown) ||
          (from.families == 0 && from.nodes.empty()))
        continue;
      out_.num(kHands);
      out_.str(to);
      event(from, arg, call->getBeginLoc());
    }
  }

  clang::ASTContext &context_;
  FactNames names_;
  FactWriter &out_;
  const clang::NamedDecl *at_ = nullptr;
  const clang::FunctionDecl *fn_ = nullptr; // null in an initializer
  llvm::DenseMap<const clang::VarDecl *,
                 llvm::SmallVector<const clang::Expr *, 2>>
      values_;
  llvm::DenseSet<const clang::VarDecl *> unclear_;
  llvm::DenseSet<const clang::VarDecl *> changed_;
  llvm::DenseSet<const clang::VarDecl *> visiting_;
  Conditions conditions_;
  llvm::StringSet<> visited_;
};

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

struct EventFact {
  uint32_t accepts = 0;    // a release
  llvm::StringRef release; // its name
  std::string to;          // Hands: the callee's parameter
  uint32_t families = 0;
  std::vector<llvm::StringRef> nodes;
  llvm::StringRef text;
  llvm::StringRef scope;
  llvm::StringRef callerName;
  llvm::StringRef site;
};

class Analysis {
public:
  explicit Analysis(const FactCheckInput &input)
      : complete_(input.coverageComplete) {
    for (const CheckFacts *facts : input.tus)
      read(facts->bytes);
  }

  void run(std::vector<Diagnostic> &diagnostics) {
    settleValues();
    settleReleases();
    for (const EventFact &event : events_) {
      if (event.accepts) {
        judge(event, event.accepts, event.release, "", diagnostics);
        continue;
      }
      auto it = releases_.find(event.to);
      if (it != releases_.end() && it->second.accepts &&
          !it->second.unclear)
        judge(event, it->second.accepts, it->second.name,
              functionOf(event.to), diagnostics);
    }
  }

private:
  struct Place {
    uint32_t families = 0;
    std::set<std::string> from;
    llvm::StringRef where; // the first allocation stored to it
    llvm::StringRef site;
  };
  struct ParameterRelease {
    uint32_t accepts = 0;
    llvm::StringRef name;
    bool unclear = false;
  };

  static std::vector<llvm::StringRef> readNodes(FactReader &in) {
    std::vector<llvm::StringRef> out;
    const uint64_t n = in.num();
    for (uint64_t i = 0; i < n && in.ok(); ++i)
      out.push_back(in.str());
    return out;
  }

  void read(llvm::StringRef bytes) {
    FactReader in(bytes);
    while (in.more()) {
      const uint32_t kind = in.u32();
      switch (kind) {
      case kValue: {
        const llvm::StringRef node = in.str();
        const uint32_t families = in.u32();
        const std::vector<llvm::StringRef> nodes = readNodes(in);
        const llvm::StringRef where = in.str();
        const llvm::StringRef site = in.str();
        if (!in.ok())
          return;
        Place &place = places_[node.str()];
        place.families |= families;
        for (llvm::StringRef from : nodes)
          place.from.insert(from.str());
        if ((families & ~kUnknown) &&
            (place.site.empty() || site < place.site)) {
          place.where = where;
          place.site = site;
        }
        break;
      }
      case kRelease:
      case kHands: {
        EventFact event;
        if (kind == kRelease) {
          event.accepts = in.u32();
          event.release = in.str();
        } else {
          event.to = in.str().str();
        }
        event.families = in.u32();
        event.nodes = readNodes(in);
        event.text = in.str();
        event.scope = in.str();
        event.callerName = in.str();
        event.site = in.str();
        if (!in.ok())
          return;
        events_.push_back(std::move(event));
        break;
      }
      case kFrees: {
        const llvm::StringRef node = in.str();
        ParameterRelease release;
        release.accepts = in.u32();
        release.name = in.str();
        if (!in.ok())
          return;
        release.unclear = release.accepts == 0;
        merge(releases_[node.str()], release);
        break;
      }
      case kMayRelay:
      case kRelays: {
        const llvm::StringRef node = in.str();
        const llvm::StringRef to = in.str();
        if (in.ok())
          relays_[node.str()].emplace(to.str(), kind == kRelays);
        break;
      }
      default:
        return;
      }
    }
  }

  // Two releases of one parameter that accept different families: the
  // function knows which applies, this check does not.
  static bool merge(ParameterRelease &into, const ParameterRelease &from) {
    if (into.accepts == 0 && !into.unclear) {
      into = from;
      return from.accepts != 0 || from.unclear;
    }
    if (into.unclear || (into.accepts == from.accepts && !from.unclear) ||
        (from.accepts == 0 && !from.unclear))
      return false;
    into.unclear = true;
    return true;
  }

  void settleReleases() {
    bool changed = true;
    for (unsigned round = 0; changed && round < 32; ++round) {
      changed = false;
      for (const auto &[node, targets] : relays_)
        for (const auto &[to, always] : targets)
          if (auto it = releases_.find(to); it != releases_.end()) {
            ParameterRelease from = it->second;
            from.unclear = from.unclear || !always;
            changed = merge(releases_[node], from) || changed;
          }
    }
  }

  void settleValues() {
    // A place no fact describes: a function without an indexed body, a
    // field nothing indexed stores to.
    std::set<std::string> undefined;
    for (const auto &[node, place] : places_)
      for (const std::string &from : place.from)
        if (!places_.count(from))
          undefined.insert(from);
    for (const EventFact &event : events_)
      for (llvm::StringRef from : event.nodes)
        if (!places_.count(from.str()))
          undefined.insert(from.str());
    for (const std::string &node : undefined)
      places_[node].families = kUnknown;
    bool changed = true;
    while (changed) {
      changed = false;
      for (auto &[node, place] : places_)
        for (const std::string &from : place.from) {
          const Place &source = places_.at(from);
          const uint32_t families = place.families | source.families;
          if (families == place.families)
            continue;
          place.families = families;
          if (place.site.empty()) {
            place.where = source.where;
            place.site = source.site;
          }
          changed = true;
        }
    }
  }

  static std::string functionOf(const std::string &node) {
    return node.substr(node.find(':') + 1);
  }

  void judge(const EventFact &event, uint32_t accepts, llvm::StringRef release,
             const std::string &through,
             std::vector<Diagnostic> &diagnostics) {
    uint32_t families = event.families;
    const Place *allocated = nullptr;
    for (llvm::StringRef node : event.nodes) {
      const Place &place = places_.at(node.str());
      families |= place.families;
      if (!place.site.empty() && !allocated)
        allocated = &place;
    }
    if (families == 0 || (families & kUnknown) || (families & accepts))
      return;
    Diagnostic diag;
    diag.callLocation = event.site.str();
    diag.message = "Memory is released by another family than allocated it: " +
                   event.callerName.str() + " passes '" + event.text.str() +
                   "' to " + release.str();
    if (!through.empty())
      diag.message += " through a function that releases its parameter";
    diag.message += ", but it comes from " + familyNames(families);
    if (allocated)
      diag.message += " (" + allocated->where.str() + " at " +
                      allocated->site.str() + ")";
    diag.message += ", and no allocation that reaches it is one " +
                    release.str() + " accepts.";
    diag.entities = {event.text.str(), release.str(), familyNames(families)};
    diag.scope = event.scope.str();
    if (!complete_) {
      diag.message += " Not proven: a translation unit failed to parse, and "
                      "may store another value.";
      diag.note = true;
    }
    diagnostics.push_back(std::move(diag));
  }

  bool complete_;
  std::map<std::string, Place> places_;
  std::map<std::string, ParameterRelease> releases_;
  // With whether each is always reached.
  std::map<std::string, std::set<std::pair<std::string, bool>>> relays_;
  std::vector<EventFact> events_;
};

} // namespace

void collectAllocatorFacts(clang::ASTContext &context, FactWriter &out) {
  Collector(context, out).run();
}

void analyzeAllocators(const FactCheckInput &input,
                       std::vector<Diagnostic> &diagnostics) {
  Analysis(input).run(diagnostics);
}

} // namespace vycor

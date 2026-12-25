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

#include "vycor/check/InferredFormat.h"

#include "vycor/check/FactAst.h"
#include "vycor/check/GlobalIndex.h"

#include "clang/AST/Attr.h"
#include "clang/AST/DeclTemplate.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>
#include <optional>

namespace vycor {

namespace {

// ---------------------------------------------------------------------------
// The facts, one record after another; each starts with its kind.
//
//   Forward   str fn, num param
//               fn passes the parameter to a known format argument, and
//               hands on arguments of its own (handsOn)
//   Call      str callee, num param, str calleeName, num extra,
//             num handsOn, num origin, <origin operand>, str caller,
//             str callerName, str site, str text
//   Literal   str callee, num param, num hasPercent
//               some call passes a literal (no site: only the fact counts)
//   Returns   str fn, num literalOnly
//   Override  str method, str overridden (at any distance)
//
// `extra` is the number of arguments a call passes for the format to
// describe, or kPassesList when the callee takes a va_list. For a callee
// with a fixed parameter list it is 0 only when every parameter after the
// format is left to a default and there is one: failure(at, text) for
// failure(where, format, name = nullptr). A callee without such parameters
// formats something else the call passed (print(values, count, format)).
// `handsOn` says that the caller passes on its own argument list, or its own
// parameters: with its parameter as the format, it is a wrapper if the
// callee is.
// ---------------------------------------------------------------------------

enum RecordKind : uint32_t {
  kForward = 1,
  kCall = 2,
  kLiteral = 3,
  kReturns = 4,
  kOverride = 5,
};

constexpr uint32_t kPassesList = 1u << 20;
// Parameters past this one are not matched between a method and those it
// overrides.
constexpr uint32_t kMaxOverrideParams = 16;

// Where a character pointer comes from, the least alarming first: an
// expression with several sources is the last of them.
enum OriginKind : uint32_t {
  kOriginLiteral = 0,        // literal text without a conversion
  kOriginLiteralPercent = 1, // literal text with one
  kOriginParam = 2,          // the caller's parameter (operand: its index)
  kOriginReturned = 3,       // a function's result (operand: its key)
  kOriginOther = 4,
};

struct Origin {
  OriginKind kind = kOriginLiteral;
  uint32_t param = 0;
  const clang::FunctionDecl *function = nullptr;
};

Origin worse(const Origin &a, const Origin &b) {
  return b.kind > a.kind ? b : a;
}

bool isCharPointer(clang::QualType type) {
  if (type.isNull())
    return false;
  const auto *pointer = type->getAs<clang::PointerType>();
  return pointer && pointer->getPointeeType()->isAnyCharacterType();
}

// "100%" and "%%" print as text; a '%' before anything else converts.
bool hasConversion(llvm::StringRef text) {
  for (size_t i = text.find('%'); i != llvm::StringRef::npos;
       i = text.find('%', i)) {
    if (i + 1 < text.size() && text[i + 1] == '%') {
      i += 2;
      continue;
    }
    return true;
  }
  return false;
}

// Library functions whose result is fixed text.
bool returnsFixedText(const clang::FunctionDecl *fn) {
  const clang::IdentifierInfo *id = fn->getIdentifier();
  return id && llvm::StringSwitch<bool>(id->getName())
                   .Cases("strerror", "strerror_r", "strerror_l", true)
                   .Cases("strsignal", "gai_strerror", "hstrerror", true)
                   .Cases("setlocale", "asctime", "ctime", true)
                   .Default(false);
}

// gettext and its relatives return the translation of an argument; the
// headers say so with format_arg where they can.
std::optional<unsigned> translatedArgument(const clang::FunctionDecl *fn) {
  if (const auto *attr = fn->getAttr<clang::FormatArgAttr>()) {
    const unsigned idx = attr->getFormatIdx().getASTIndex();
    return idx;
  }
  const clang::IdentifierInfo *id = fn->getIdentifier();
  if (!id)
    return std::nullopt;
  return llvm::StringSwitch<std::optional<unsigned>>(id->getName())
      .Cases("gettext", "_", "N_", "ngettext", 0u)
      .Cases("dgettext", "dcgettext", "dngettext", 1u)
      .Default(std::nullopt);
}

// The index of a function's format parameter when its declaration carries
// a printf-family attribute (the compiler adds it to the libc functions).
std::optional<unsigned> declaredFormat(const clang::FunctionDecl *fn) {
  for (const auto *attr : fn->specific_attrs<clang::FormatAttr>()) {
    if (!attr->getType()->getName().contains("printf"))
      continue;
    int idx = attr->getFormatIdx() - 1;
    const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(fn);
    if (method && method->isInstance())
      --idx;
    if (idx >= 0)
      return static_cast<unsigned>(idx);
  }
  return std::nullopt;
}

bool hasFormatAttr(const clang::FunctionDecl *fn) {
  return fn->hasAttr<clang::FormatAttr>();
}

bool isVaList(const clang::ASTContext &context, clang::QualType type) {
  const clang::QualType builtin = context.getBuiltinVaListType();
  if (context.hasSameUnqualifiedType(type, builtin))
    return true;
  return builtin->isArrayType() &&
         context.hasSameUnqualifiedType(type,
                                        context.getArrayDecayedType(builtin));
}

// How a function takes the arguments its format describes: "...", a
// template parameter pack, or a va_list.
struct ArgumentList {
  bool variadic = false;
  bool list = false;
  std::optional<unsigned> pack; // index of the pack's first parameter
  explicit operator bool() const { return variadic || list || pack; }
};

ArgumentList argumentList(const clang::ASTContext &context,
                          const clang::FunctionDecl *fn) {
  ArgumentList out;
  out.variadic = fn->isVariadic();
  for (const clang::ParmVarDecl *param : fn->parameters())
    out.list = out.list || isVaList(context, param->getType());
  if (const clang::FunctionDecl *pattern = fn->getTemplateInstantiationPattern())
    for (unsigned i = 0; i < pattern->getNumParams(); ++i)
      if (pattern->getParamDecl(i)->isParameterPack()) {
        out.pack = i;
        break;
      }
  return out;
}

class Collector {
public:
  Collector(clang::ASTContext &context, FactWriter &out)
      : context_(context), names_(context), out_(out) {}

  void run() {
    forEachFunctionBody(context_, [&](const clang::FunctionDecl *fn) {
      function(fn);
    });
  }

private:
  using Assignments =
      llvm::DenseMap<const clang::VarDecl *,
                     llvm::SmallVector<const clang::Expr *, 2>>;

  // Every method this one overrides, at any distance: a class in between
  // may only declare it, and no body then says what that one overrides.
  void overrides(llvm::StringRef key, const clang::CXXMethodDecl *method) {
    llvm::SetVector<const clang::CXXMethodDecl *> bases;
    bases.insert(method->overridden_methods().begin(),
                 method->overridden_methods().end());
    for (size_t i = 0; i < bases.size(); ++i) {
      const clang::CXXMethodDecl *base = bases[i];
      bases.insert(base->overridden_methods().begin(),
                   base->overridden_methods().end());
      if (const llvm::StringRef baseKey = names_.key(base); !baseKey.empty()) {
        out_.num(kOverride);
        out_.str(key);
        out_.str(baseKey);
      }
    }
  }

  void function(const clang::FunctionDecl *fn) {
    const llvm::StringRef key = names_.key(fn);
    if (key.empty() || !functions_.insert(key).second)
      return;
    fn_ = fn;
    collectAssignments();
    if (const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(fn))
      overrides(key, method);

    const bool returnsText = isCharPointer(fn->getReturnType());
    Origin returned;
    forEachStmt(fn, [&](const clang::Stmt *stmt) {
      if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
        if (llvm::isa<clang::CXXOperatorCallExpr>(call))
          return;
        if (const clang::FunctionDecl *callee = calleeOf(call))
          this->call(callee, {call->getArgs(), call->getNumArgs()},
                     call->getBeginLoc());
      } else if (const auto *made =
                     llvm::dyn_cast<clang::CXXConstructExpr>(stmt)) {
        this->call(made->getConstructor(),
                   {made->getArgs(), made->getNumArgs()},
                   made->getBeginLoc());
      } else if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(stmt)) {
        if (returnsText && ret->getRetValue())
          returned = worse(returned, origin(ret->getRetValue()));
      }
    });
    if (returnsText) {
      out_.num(kReturns);
      out_.str(key);
      out_.num(returned.kind == kOriginLiteral);
    }
  }

  // Every value a local character pointer of the function is given.
  void collectAssignments() {
    assignments_.clear();
    escaped_.clear();
    forEachStmt(fn_, [&](const clang::Stmt *stmt) {
      if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt)) {
        for (const clang::Decl *decl : decls->decls())
          if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl))
            if (var->hasInit() && isCharPointer(var->getType()))
              assignments_[var].push_back(var->getInit());
      } else if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
        if (!op->isAssignmentOp())
          return;
        if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(
                op->getLHS()->IgnoreParens()))
          if (const auto *var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl());
              var && isCharPointer(var->getType()) &&
              op->getOpcode() == clang::BO_Assign)
            assignments_[var].push_back(op->getRHS());
      } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
        if (op->getOpcode() != clang::UO_AddrOf)
          return;
        if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(
                op->getSubExpr()->IgnoreParens()))
          if (const auto *var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl()))
            escaped_.insert(var);
      }
    });
  }

  Origin origin(const clang::Expr *expr) {
    visiting_.clear();
    return originOf(expr, 0);
  }

  Origin originOf(const clang::Expr *expr, unsigned depth) {
    const Origin other{kOriginOther, 0, nullptr};
    if (!expr || depth > 16)
      return other;
    if (expr->isNullPointerConstant(context_,
                                    clang::Expr::NPC_ValueDependentIsNotNull))
      return {};
    expr = stripCasts(expr);
    if (const auto *text = llvm::dyn_cast<clang::StringLiteral>(expr)) {
      if (text->getCharByteWidth() != 1)
        return {};
      return {hasConversion(text->getString()) ? kOriginLiteralPercent
                                               : kOriginLiteral,
              0, nullptr};
    }
    if (llvm::isa<clang::PredefinedExpr>(expr))
      return {};
    if (const auto *cond =
            llvm::dyn_cast<clang::AbstractConditionalOperator>(expr))
      return worse(originOf(cond->getTrueExpr(), depth + 1),
                   originOf(cond->getFalseExpr(), depth + 1));
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(expr)) {
      if (op->getOpcode() == clang::BO_Comma ||
          op->getOpcode() == clang::BO_Assign)
        return originOf(op->getRHS(), depth + 1);
      if (op->isAdditiveOp())
        return originOf(op->getLHS()->getType()->isPointerType()
                            ? op->getLHS()
                            : op->getRHS(),
                        depth + 1);
      return other;
    }
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(expr)) {
      const clang::FunctionDecl *callee = calleeOf(call);
      if (!callee)
        return other;
      if (auto idx = translatedArgument(callee); idx && *idx < call->getNumArgs())
        return originOf(call->getArg(*idx), depth + 1);
      if (returnsFixedText(callee))
        return {};
      if (names_.inSystemHeader(callee->getLocation()) ||
          !isCharPointer(callee->getReturnType()))
        return other;
      return {kOriginReturned, 0, callee};
    }
    if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr)) {
      const auto *var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl());
      return var ? originOfVariable(var, depth) : other;
    }
    if (llvm::isa<clang::MemberExpr, clang::ArraySubscriptExpr>(expr))
      return originOfTable(expr);
    return other;
  }

  Origin originOfVariable(const clang::VarDecl *var, unsigned depth) {
    const Origin other{kOriginOther, 0, nullptr};
    if (escaped_.contains(var))
      return other;
    if (const auto *param = llvm::dyn_cast<clang::ParmVarDecl>(var)) {
      if (param->getDeclContext() != fn_)
        return other;
      // The parameter's own value, and what the function may put in it.
      Origin out{kOriginParam, param->getFunctionScopeIndex(), nullptr};
      return assigned(param, out, depth);
    }
    if (var->getType()->isArrayType() || var->getType().isConstQualified()) {
      // char text[] = "..." may be written to; const char text[] may not.
      const clang::VarDecl *definition = nullptr;
      const clang::Expr *init = var->getAnyInitializer(definition);
      const bool fixed =
          var->getType().isConstQualified() ||
          context_.getBaseElementType(var->getType()).isConstQualified();
      return init && fixed ? originOf(init, depth + 1) : other;
    }
    if (var->isLocalVarDecl() && !var->isStaticLocal() &&
        var->getDeclContext() == fn_)
      return assignments_.count(var) ? assigned(var, {}, depth) : other;
    return other;
  }

  Origin assigned(const clang::VarDecl *var, Origin out, unsigned depth) {
    if (!visiting_.insert(var).second)
      return out; // p = p + 1: no new source
    auto it = assignments_.find(var);
    if (it != assignments_.end())
      for (const clang::Expr *value : it->second)
        out = worse(out, originOf(value, depth + 1));
    visiting_.erase(var);
    return out;
  }

  // An element of a table of the program's own whose initializer holds
  // only literals: names[i], table[i].text.
  Origin originOfTable(const clang::Expr *expr) {
    const Origin other{kOriginOther, 0, nullptr};
    while (true) {
      expr = stripCasts(expr);
      if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(expr)) {
        if (member->isArrow())
          return other;
        expr = member->getBase();
      } else if (const auto *index =
                     llvm::dyn_cast<clang::ArraySubscriptExpr>(expr)) {
        expr = index->getBase();
      } else {
        break;
      }
    }
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr);
    const auto *var =
        ref ? llvm::dyn_cast<clang::VarDecl>(ref->getDecl()) : nullptr;
    if (!var || !var->hasGlobalStorage())
      return other;
    const clang::VarDecl *definition = nullptr;
    const clang::Expr *init = var->getAnyInitializer(definition);
    if (!init || !llvm::isa<clang::InitListExpr>(init->IgnoreImplicit()))
      return other;
    Origin out;
    forEachStmt(init, [&](const clang::Stmt *stmt) {
      if (const auto *text = llvm::dyn_cast<clang::StringLiteral>(stmt)) {
        if (text->getCharByteWidth() == 1 && hasConversion(text->getString()))
          out = worse(out, {kOriginLiteralPercent, 0, nullptr});
      } else if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(stmt)) {
        if (isCharPointer(ref->getType()))
          out = other;
      }
    });
    return out;
  }

  void call(const clang::FunctionDecl *callee,
            llvm::ArrayRef<const clang::Expr *> args,
            clang::SourceLocation loc) {
    const std::optional<unsigned> known = declaredFormat(callee);
    if (known) {
      if (*known >= args.size() ||
          !(argumentList(context_, fn_) ||
            passesOwnParameter(args.drop_front(*known + 1))))
        return;
      const Origin from = origin(args[*known]);
      if (from.kind == kOriginParam) {
        out_.num(kForward);
        out_.str(names_.key(fn_));
        out_.num(from.param);
      }
      return;
    }
    // Declared with a format attribute of another family (scanf, strftime),
    // or a library function whose body no TU holds.
    if (hasFormatAttr(callee) || names_.inSystemHeader(callee->getLocation()))
      return;
    const llvm::StringRef key = names_.key(callee);
    if (key.empty())
      return;
    const ArgumentList list = argumentList(context_, callee);
    uint32_t extra = 0;
    if (list.variadic)
      extra = static_cast<uint32_t>(
          args.size() - std::min<size_t>(args.size(), callee->getNumParams()));
    else if (list.pack)
      extra = callee->getNumParams() - *list.pack;
    else if (list.list)
      extra = kPassesList;
    // An instantiation with an empty pack passes nothing and hands on all.
    const ArgumentList own = argumentList(context_, fn_);
    const bool handsOnList = own && (extra != 0 || own.pack);
    const size_t count = std::min<size_t>(args.size(), callee->getNumParams());
    for (unsigned i = 0; i < count; ++i) {
      if (!isCharPointer(callee->getParamDecl(i)->getType()))
        continue;
      const Origin from = origin(args[i]);
      uint32_t passed = extra;
      if (!list)
        passed = i + 1 == count ||
                 !llvm::all_of(args.drop_front(i + 1),
                               [](const clang::Expr *later) {
                                 return llvm::isa<clang::CXXDefaultArgExpr>(
                                     later);
                               });
      if (from.kind <= kOriginLiteralPercent) {
        const bool percent = from.kind == kOriginLiteralPercent;
        if (literals_
                .insert((key + "|" + llvm::Twine(2 * i + percent)).str())
                .second) {
          out_.num(kLiteral);
          out_.str(key);
          out_.num(i);
          out_.num(percent);
        }
        continue;
      }
      out_.num(kCall);
      out_.str(key);
      out_.num(i);
      out_.str(callee->getQualifiedNameAsString());
      out_.num(passed);
      out_.num(handsOnList || (from.kind == kOriginParam &&
                               passesOwnParameter(args.drop_front(i + 1))));
      out_.num(from.kind);
      if (from.kind == kOriginParam)
        out_.num(from.param);
      else if (from.kind == kOriginReturned)
        out_.str(names_.key(from.function));
      out_.str(names_.key(fn_));
      out_.str(fn_->getQualifiedNameAsString());
      out_.str(names_.at(loc));
      out_.str(textOf(args[i]));
    }
  }

  // Whether an argument is made from a parameter of the function.
  bool passesOwnParameter(llvm::ArrayRef<const clang::Expr *> args) const {
    bool found = false;
    for (const clang::Expr *arg : args)
      forEachStmt(arg, [&](const clang::Stmt *stmt) {
        if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(stmt))
          if (const auto *param =
                  llvm::dyn_cast<clang::ParmVarDecl>(ref->getDecl()))
            found = found || param->getDeclContext() == fn_;
      });
    return found;
  }

  std::string textOf(const clang::Expr *expr) const {
    std::string text;
    llvm::raw_string_ostream os(text);
    expr->IgnoreParenImpCasts()->printPretty(os, nullptr,
                                             context_.getPrintingPolicy());
    os.flush();
    for (char &c : text)
      if (c == '\n' || c == '\t')
        c = ' ';
    if (text.size() > 60)
      text = text.substr(0, 57) + "...";
    return text;
  }

  clang::ASTContext &context_;
  FactNames names_;
  FactWriter &out_;
  const clang::FunctionDecl *fn_ = nullptr;
  Assignments assignments_;
  llvm::DenseSet<const clang::VarDecl *> escaped_;
  llvm::DenseSet<const clang::VarDecl *> visiting_;
  llvm::StringSet<> functions_;
  llvm::StringSet<> literals_;
};

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

struct CallFact {
  uint32_t callee; // slot: a parameter of a function
  uint32_t caller; // the caller's parameter's slot, when origin is Param
  uint32_t extra;
  bool handsOn;
  OriginKind origin;
  llvm::StringRef returned; // Returned: the function
  llvm::StringRef calleeName;
  llvm::StringRef callerKey;
  llvm::StringRef callerName;
  llvm::StringRef site;
  llvm::StringRef text;
};

class Analysis {
public:
  explicit Analysis(const FactCheckInput &input) {
    for (const CheckFacts *facts : input.tus)
      read(facts->bytes);
  }

  void run(std::vector<Diagnostic> &diagnostics) {
    settleReturns();
    linkOverrides();
    inferWrappers();
    for (const CallFact &call : calls_)
      if (call.extra == 0 && slots_[call.callee].wrapper)
        report(call, diagnostics);
  }

private:
  struct Slot {
    bool wrapper = false;
    bool literalText = false;    // some call passes a literal
    bool literalPercent = false; // some call passes one with a conversion
    llvm::SmallVector<uint32_t, 2> calls; // calls passing this parameter
    // The same parameter of the methods overridden: a call of one of them
    // may land here.
    llvm::SmallVector<uint32_t, 1> overrides;
  };

  uint32_t slot(llvm::StringRef fn, uint32_t param) {
    auto [it, added] = slotOf_.try_emplace(
        (fn + "#" + llvm::Twine(param)).str(),
        static_cast<uint32_t>(slots_.size()));
    if (added)
      slots_.emplace_back();
    return it->second;
  }

  void read(llvm::StringRef bytes) {
    // The reader's strings are views into the facts, which outlive this.
    FactReader in(bytes);
    while (in.more()) {
      switch (in.u32()) {
      case kForward: {
        const llvm::StringRef fn = in.str();
        slots_[slot(fn, in.u32())].wrapper = true;
        break;
      }
      case kCall: {
        CallFact call;
        const llvm::StringRef callee = in.str();
        call.callee = slot(callee, in.u32());
        call.calleeName = in.str();
        call.extra = in.u32();
        call.handsOn = in.num() != 0;
        const uint32_t origin = in.u32();
        call.origin = static_cast<OriginKind>(
            std::min<uint32_t>(origin, kOriginOther));
        uint32_t param = 0;
        if (call.origin == kOriginParam)
          param = in.u32();
        else if (call.origin == kOriginReturned)
          call.returned = in.str();
        call.callerKey = in.str();
        call.callerName = in.str();
        call.site = in.str();
        call.text = in.str();
        call.caller =
            call.origin == kOriginParam ? slot(call.callerKey, param) : 0;
        if (!in.ok())
          return;
        // A header's calls are seen by every TU that includes it.
        if (seen_
                .insert((call.site + "#" + llvm::Twine(call.callee) + "#" +
                         call.callerKey)
                            .str())
                .second) {
          slots_[call.callee].calls.push_back(
              static_cast<uint32_t>(calls_.size()));
          calls_.push_back(call);
        }
        break;
      }
      case kLiteral: {
        const llvm::StringRef callee = in.str();
        Slot &s = slots_[slot(callee, in.u32())];
        s.literalText = true;
        s.literalPercent = in.num() != 0 || s.literalPercent;
        break;
      }
      case kReturns: {
        const llvm::StringRef fn = in.str();
        const bool literalOnly = in.num() != 0;
        auto [it, added] = returnsLiteral_.try_emplace(fn, literalOnly);
        if (!added)
          it->second = it->second && literalOnly;
        break;
      }
      case kOverride: {
        const llvm::StringRef method = in.str();
        overrides_.emplace_back(method, in.str());
        break;
      }
      default:
        return;
      }
    }
  }

  // A call whose text a function returns that returns only literals passes
  // a literal.
  void settleReturns() {
    for (CallFact &call : calls_) {
      if (call.origin != kOriginReturned)
        continue;
      auto it = returnsLiteral_.find(call.returned);
      call.origin = it != returnsLiteral_.end() && it->second ? kOriginLiteral
                                                              : kOriginOther;
      if (call.origin == kOriginLiteral)
        slots_[call.callee].literalText = true;
    }
  }

  void linkOverrides() {
    llvm::StringSet<> linked; // a header's methods, once per TU
    for (const auto &[method, base] : overrides_) {
      if (!linked.insert((method + "|" + base).str()).second)
        continue;
      for (uint32_t param = 0; param < kMaxOverrideParams; ++param) {
        auto it = slotOf_.find((method + "#" + llvm::Twine(param)).str());
        if (it == slotOf_.end())
          continue;
        const uint32_t own = it->second;
        const uint32_t above = slot(base, param); // may grow slots_
        slots_[own].overrides.push_back(above);
      }
    }
  }

  // A function that hands on arguments of its own, with its parameter as a
  // wrapper's format, is a wrapper; so is the method a wrapper overrides.
  void inferWrappers() {
    bool changed = true;
    while (changed) {
      changed = false;
      for (const CallFact &call : calls_)
        if (call.origin == kOriginParam && slots_[call.callee].wrapper &&
            !slots_[call.caller].wrapper && call.handsOn) {
          slots_[call.caller].wrapper = true;
          changed = true;
        }
      for (const Slot &s : slots_)
        if (s.wrapper)
          for (uint32_t base : s.overrides) {
            changed = changed || !slots_[base].wrapper;
            slots_[base].wrapper = true;
          }
    }
  }

  // What the callers of a parameter that is used as a format pass it.
  struct Incoming {
    const CallFact *text = nullptr; // a call passing it non-literal text
    bool percent = false;           // a call passing a literal with a '%'
    bool literal = false;
  };

  Incoming incoming(uint32_t start) const {
    Incoming out;
    llvm::DenseSet<uint32_t> visited{start};
    llvm::SmallVector<uint32_t, 8> work{start};
    while (!work.empty()) {
      const Slot &s = slots_[work.pop_back_val()];
      for (uint32_t base : s.overrides)
        if (visited.insert(base).second)
          work.push_back(base);
      out.literal = out.literal || s.literalText;
      out.percent = out.percent || s.literalPercent;
      for (uint32_t id : s.calls) {
        const CallFact &call = calls_[id];
        if (call.origin == kOriginOther &&
            (!out.text || call.site < out.text->site))
          out.text = &call;
        if (call.origin == kOriginParam && visited.insert(call.caller).second)
          work.push_back(call.caller);
      }
    }
    return out;
  }

  void report(const CallFact &call, std::vector<Diagnostic> &diagnostics) {
    Diagnostic diag;
    std::string why;
    if (call.origin == kOriginParam) {
      // The caller hands its own parameter on. When it takes an argument
      // list itself, its callers' formats are its callers' business.
      if (slots_[call.caller].wrapper)
        return;
      const Incoming from = incoming(call.caller);
      if (from.text)
        why = " '" + call.text.str() + "' is a parameter of " +
              call.callerName.str() + ", and " + from.text->callerName.str() +
              " passes it " + quoted(from.text->text) + " at " +
              from.text->site.str() + ".";
      else if (from.percent)
        why = " '" + call.text.str() + "' is a parameter of " +
              call.callerName.str() +
              ", and a caller passes it a literal that holds a '%'.";
      else if (from.literal)
        return; // every caller passes plain literal text
      else {
        why = " '" + call.text.str() + "' is a parameter of " +
              call.callerName.str() + ", which nothing indexed calls.";
        diag.note = true;
      }
    } else if (call.origin != kOriginOther) {
      return;
    }
    diag.callLocation = call.site.str();
    diag.message =
        "Text that is not a literal is used as a format string: " +
        call.callerName.str() + " passes " + quoted(call.text) + " to " +
        call.calleeName.str() +
        ", which hands it to a printf-style function as the format, and no "
        "argument follows it." +
        why +
        " A '%' in the text reads arguments that were never passed; pass "
        "\"%s\" and the text, and declare " +
        call.calleeName.str() + " with __attribute__((format)).";
    diag.entities = {call.calleeName.str(), call.text.str()};
    diag.scope = call.callerKey.str();
    diagnostics.push_back(std::move(diag));
  }

  static std::string quoted(llvm::StringRef text) {
    return "'" + text.str() + "'";
  }

  std::vector<Slot> slots_;
  llvm::StringMap<uint32_t> slotOf_;
  std::vector<CallFact> calls_;
  llvm::StringSet<> seen_;
  llvm::StringMap<bool> returnsLiteral_;
  std::vector<std::pair<llvm::StringRef, llvm::StringRef>> overrides_;
};

} // namespace

void collectInferredFormatFacts(clang::ASTContext &context, FactWriter &out) {
  Collector(context, out).run();
}

void analyzeInferredFormats(const FactCheckInput &input,
                            std::vector<Diagnostic> &diagnostics) {
  Analysis(input).run(diagnostics);
}

} // namespace vycor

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
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringSet.h"

#include <algorithm>
#include <map>
#include <optional>
#include <tuple>

namespace vycor {

namespace {

// ---------------------------------------------------------------------------
// The facts, one record after another; each starts with its kind.
//
//   Forward   str fn, num param
//               fn passes the parameter to a known format argument, and
//               hands on arguments of its own (handsOn)
//   Call      str callee, num param, str calleeName, num passed,
//             num handsOn, <sources>, str caller, str callerName,
//             str scope, str site, str text
//   Literal   str callee, num param, num hasPercent
//               some call passes a literal (no site: only the fact counts)
//   Returns   str fn, num literalOnly
//   Override  str method, str overridden (at any distance)
//
// <sources> is everything the format can be: num other, num percent (a
// literal with a conversion), num n, n * num param (of the caller), num m,
// m * str fn (what the function returns).
//
// `passed` is the number of arguments the call writes after the format,
// or kPassesList when the callee takes a va_list. For a callee with a fixed
// parameter list whose last parameter is the format it is 1: such a
// function formats something else the call passed (print(values, count,
// format)). `handsOn` says that the caller passes on its own argument list,
// or its own parameters: with its parameter as the format, it is a wrapper
// if the callee is.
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

// Everything a character pointer can be. Literal text without a conversion
// leaves no trace: an empty Origin is a harmless format.
struct Origin {
  bool other = false;   // text from somewhere the check does not follow
  bool percent = false; // literal text with a conversion
  llvm::SmallSetVector<uint32_t, 1> params; // the function's own parameters
  llvm::SmallSetVector<const clang::FunctionDecl *, 1> functions; // results

  static Origin unknown() {
    Origin out;
    out.other = true;
    return out;
  }
  [[nodiscard]] bool isLiteral() const {
    return !other && params.empty() && functions.empty();
  }
  void add(const Origin &from) {
    other = other || from.other;
    percent = percent || from.percent;
    params.insert(from.params.begin(), from.params.end());
    functions.insert(from.functions.begin(), from.functions.end());
  }
};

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
  return id && isOneOf(id->getName(),
                       {"strerror", "strerror_r", "strerror_l", "strsignal",
                        "gai_strerror", "hstrerror", "setlocale", "asctime",
                        "ctime"});
}

// gettext and its relatives return the translation of an argument, the
// plural ones of either of two; the headers say so with format_arg where
// they can.
llvm::SmallVector<unsigned, 2>
translatedArguments(const clang::FunctionDecl *fn) {
  llvm::SmallVector<unsigned, 2> out;
  for (const auto *attr : fn->specific_attrs<clang::FormatArgAttr>())
    out.push_back(attr->getFormatIdx().getASTIndex());
  const clang::IdentifierInfo *id = fn->getIdentifier();
  if (!out.empty() || !id)
    return out;
  const llvm::StringRef name = id->getName();
  if (isOneOf(name, {"gettext", "_", "N_"}))
    out = {0};
  else if (isOneOf(name, {"dgettext", "dcgettext"}))
    out = {1};
  else if (name == "ngettext")
    out = {0, 1};
  else if (isOneOf(name, {"dngettext", "dcngettext"}))
    out = {1, 2};
  return out;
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
  if (builtin->isPointerType()) {
    // Where it is a plain char *, only the name tells one from a buffer.
    while (const auto *alias = type->getAs<clang::TypedefType>()) {
      const llvm::StringRef name = alias->getDecl()->getName();
      if (name == "va_list" || name.ends_with("_va_list"))
        return true;
      type = alias->desugar();
    }
    return false;
  }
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
  if (!fn)
    return out;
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
      forEachStmt(fn, [&](const clang::Stmt *stmt) { tableWrites(stmt); });
    });
    forEachInitializer(context_, [&](const clang::NamedDecl *,
                                     const clang::Expr *init) {
      forEachStmt(init, [&](const clang::Stmt *stmt) { tableWrites(stmt); });
    });
    forEachFunctionBody(context_, [&](const clang::FunctionDecl *fn) {
      function(fn);
    });
    forEachInitializer(context_, [&](const clang::NamedDecl *at,
                                     const clang::Expr *init) {
      initializer(at, init);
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
    if (key.empty() || !visited_.insert(key).second)
      return;
    at_ = fn_ = fn;
    collectAssignments();
    if (const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(fn))
      overrides(key, method);

    const bool returnsText = isCharPointer(fn->getReturnType());
    Origin returned;
    forEachStmt(fn, [&](const clang::Stmt *stmt) {
      calls(stmt);
      if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(stmt))
        if (returnsText && ret->getRetValue())
          returned.add(origin(ret->getRetValue()));
    });
    if (returnsText) {
      out_.num(kReturns);
      out_.str(key);
      out_.num(returned.isLiteral() && !returned.percent);
    }
  }

  // An initializer outside every function calls functions too.
  void initializer(const clang::NamedDecl *at, const clang::Expr *init) {
    at_ = at;
    fn_ = nullptr;
    assignments_.clear();
    escaped_.clear();
    origins_.clear();
    forEachStmt(init, [&](const clang::Stmt *stmt) { calls(stmt); });
  }

  void calls(const clang::Stmt *stmt) {
    if (const auto *made = llvm::dyn_cast<clang::CXXConstructExpr>(stmt)) {
      call(made->getConstructor(), {made->getArgs(), made->getNumArgs()},
           made->getBeginLoc());
      return;
    }
    const auto *expr = llvm::dyn_cast<clang::CallExpr>(stmt);
    const clang::FunctionDecl *callee = expr ? calleeOf(expr) : nullptr;
    if (callee)
      call(callee, argumentsOf(expr, callee), expr->getBeginLoc());
  }

  // The arguments, the first of which belongs to the callee's first
  // parameter: an operator call lists the object before them.
  static llvm::ArrayRef<const clang::Expr *>
  argumentsOf(const clang::CallExpr *call, const clang::FunctionDecl *callee) {
    llvm::ArrayRef<const clang::Expr *> args(call->getArgs(),
                                             call->getNumArgs());
    const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(callee);
    if (method && !method->isExplicitObjectMemberFunction() &&
        llvm::isa<clang::CXXOperatorCallExpr>(call) && !args.empty())
      return args.drop_front();
    return args;
  }

  // ---- writes ---------------------------------------------------------

  static bool isWritableReference(clang::QualType type) {
    return type->isReferenceType() &&
           !type.getNonReferenceType().isConstQualified();
  }

  // Calls `fn` with every expression the statement lets be written to:
  // assigned, its address taken, or bound to a reference that is not
  // const. `assigned` is the value when it is known.
  static void
  forEachWrite(const clang::Stmt *stmt,
               llvm::function_ref<void(const clang::Expr *target,
                                       const clang::Expr *assigned)>
                   fn) {
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      // p += 1 moves within the text p already has.
      if (op->getOpcode() == clang::BO_Assign)
        fn(op->getLHS(), op->getRHS());
    } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      if (op->getOpcode() == clang::UO_AddrOf)
        fn(op->getSubExpr(), nullptr);
    } else if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt)) {
      // Not the hidden reference a range-based for binds to its range.
      for (const clang::Decl *decl : decls->decls())
        if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl);
            var && var->hasInit() && !var->isImplicit() &&
            isWritableReference(var->getType()))
          fn(var->getInit(), nullptr);
    } else if (const auto *made =
                   llvm::dyn_cast<clang::CXXConstructExpr>(stmt)) {
      referenceArguments(made->getConstructor(),
                         {made->getArgs(), made->getNumArgs()}, fn);
    } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
      if (const clang::FunctionDecl *callee = calleeOf(call))
        referenceArguments(callee, argumentsOf(call, callee), fn);
    }
  }

  static void
  referenceArguments(const clang::FunctionDecl *callee,
                     llvm::ArrayRef<const clang::Expr *> args,
                     llvm::function_ref<void(const clang::Expr *,
                                             const clang::Expr *)>
                         fn) {
    const size_t count = std::min<size_t>(args.size(), callee->getNumParams());
    for (size_t i = 0; i < count; ++i)
      if (isWritableReference(callee->getParamDecl(i)->getType()))
        fn(args[i], nullptr);
  }

  static const clang::VarDecl *variableIn(const clang::Expr *expr) {
    const auto *ref =
        llvm::dyn_cast<clang::DeclRefExpr>(expr->IgnoreParenCasts());
    return ref ? llvm::dyn_cast<clang::VarDecl>(ref->getDecl()) : nullptr;
  }

  // The global table an entry such as table[i].text belongs to.
  static const clang::VarDecl *tableOf(const clang::Expr *expr) {
    while (true) {
      expr = stripCasts(expr);
      if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(expr)) {
        if (member->isArrow())
          return nullptr;
        expr = member->getBase();
      } else if (const auto *index =
                     llvm::dyn_cast<clang::ArraySubscriptExpr>(expr)) {
        expr = index->getBase();
      } else {
        break;
      }
    }
    const clang::VarDecl *var = variableIn(expr);
    return var && var->hasGlobalStorage() ? var : nullptr;
  }

  void tableWrites(const clang::Stmt *stmt) {
    forEachWrite(stmt, [&](const clang::Expr *target, const clang::Expr *) {
      if (const clang::VarDecl *table = tableOf(target))
        writtenTables_.insert(table->getCanonicalDecl());
    });
    // fill(table), where fill takes a const char **.
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt))
      for (const clang::Expr *arg : call->arguments()) {
        const auto *pointer = arg->getType()->getAs<clang::PointerType>();
        if (!pointer || pointer->getPointeeType().isConstQualified() ||
            pointer->getPointeeType()->isAnyCharacterType() ||
            !arg->IgnoreParenImpCasts()->getType()->isArrayType())
          continue;
        if (const clang::VarDecl *table = tableOf(arg))
          writtenTables_.insert(table->getCanonicalDecl());
      }
  }

  // Every value a local character pointer of the function is given.
  void collectAssignments() {
    assignments_.clear();
    escaped_.clear();
    origins_.clear();
    const auto escape = [&](const clang::Expr *target, const clang::Expr *) {
      if (const clang::VarDecl *var = variableIn(target))
        escaped_.insert(var);
    };
    forEachStmt(fn_, [&](const clang::Stmt *stmt) {
      if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt)) {
        for (const clang::Decl *decl : decls->decls())
          if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl))
            if (var->hasInit() && isCharPointer(var->getType()))
              assignments_[var].push_back(var->getInit());
      } else if (const auto *lambda = llvm::dyn_cast<clang::LambdaExpr>(stmt)) {
        // Its body is another function, which may assign what it captured.
        forEachStmt(lambda->getBody(), [&](const clang::Stmt *inner) {
          forEachWrite(inner, escape);
        });
      }
      forEachWrite(stmt, [&](const clang::Expr *target,
                             const clang::Expr *assigned) {
        const clang::VarDecl *var = variableIn(target);
        if (var && assigned && isCharPointer(var->getType()))
          assignments_[var].push_back(assigned);
        else
          escape(target, nullptr);
      });
    });
  }

  // Everything an expression can be. A local variable stands for every
  // value it is given; the answer for one is kept while its function is
  // read.
  Origin origin(const clang::Expr *expr) {
    const clang::VarDecl *var = variableIn(expr);
    if (!var)
      return originOf(expr);
    if (auto it = origins_.find(var); it != origins_.end())
      return it->second;
    Origin out = originOf(expr);
    origins_.try_emplace(var, out);
    return out;
  }

  Origin originOf(const clang::Expr *root) {
    Origin out;
    llvm::SmallVector<const clang::Expr *, 8> work{root};
    llvm::SmallPtrSet<const clang::VarDecl *, 8> followed;
    while (!work.empty()) {
      const clang::Expr *expr = work.pop_back_val();
      if (expr->isNullPointerConstant(
              context_, clang::Expr::NPC_ValueDependentIsNotNull))
        continue;
      expr = stripCasts(expr);
      if (const auto *text = llvm::dyn_cast<clang::StringLiteral>(expr)) {
        out.percent = out.percent || (text->getCharByteWidth() == 1 &&
                                      hasConversion(text->getString()));
      } else if (llvm::isa<clang::PredefinedExpr>(expr)) {
        // __func__
      } else if (const auto *cond =
                     llvm::dyn_cast<clang::AbstractConditionalOperator>(
                         expr)) {
        work.push_back(cond->getTrueExpr());
        work.push_back(cond->getFalseExpr());
      } else if (const auto *op =
                     llvm::dyn_cast<clang::BinaryOperator>(expr)) {
        if (op->getOpcode() == clang::BO_Comma ||
            op->getOpcode() == clang::BO_Assign)
          work.push_back(op->getRHS());
        else if (op->isAdditiveOp())
          work.push_back(op->getLHS()->getType()->isPointerType()
                             ? op->getLHS()
                             : op->getRHS());
        else
          out.other = true;
      } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(expr)) {
        result(call, out, work);
      } else if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr)) {
        const auto *var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl());
        if (!var)
          out.other = true;
        else if (followed.insert(var).second) // p = p + 1: no new source
          variable(var, out, work);
      } else if (llvm::isa<clang::MemberExpr, clang::ArraySubscriptExpr>(
                     expr)) {
        const clang::VarDecl *table = readableTable(expr);
        if (!table)
          out.other = true;
        else if (followed.insert(table).second)
          entries(table, out, work);
      } else {
        out.other = true;
      }
    }
    return out;
  }

  void result(const clang::CallExpr *call, Origin &out,
              llvm::SmallVectorImpl<const clang::Expr *> &work) {
    const clang::FunctionDecl *callee = calleeOf(call);
    if (!callee) {
      out.other = true;
      return;
    }
    const auto translated = translatedArguments(callee);
    if (!translated.empty()) {
      for (unsigned idx : translated) {
        if (idx < call->getNumArgs())
          work.push_back(call->getArg(idx));
        else
          out.other = true;
      }
    } else if (returnsFixedText(callee)) {
      return;
    } else if (names_.inSystemHeader(callee->getLocation()) ||
               !isCharPointer(callee->getReturnType())) {
      out.other = true;
    } else {
      out.functions.insert(callee);
    }
  }

  void variable(const clang::VarDecl *var, Origin &out,
                llvm::SmallVectorImpl<const clang::Expr *> &work) {
    const auto *param = llvm::dyn_cast<clang::ParmVarDecl>(var);
    if (escaped_.contains(var) ||
        (param && (!fn_ || param->getDeclContext() != fn_))) {
      out.other = true;
      return;
    }
    if (!param &&
        (var->getType()->isArrayType() || var->getType().isConstQualified())) {
      // char text[] = "..." may be written to; const char text[] may not.
      const clang::VarDecl *definition = nullptr;
      const clang::Expr *init = var->getAnyInitializer(definition);
      if (init && (var->getType().isConstQualified() ||
                   context_.getBaseElementType(var->getType())
                       .isConstQualified()))
        work.push_back(init);
      else
        out.other = true;
      return;
    }
    // A parameter's own value, and what the function may put in it.
    const auto it = assignments_.find(var);
    if (param)
      out.params.insert(param->getFunctionScopeIndex());
    else if (!fn_ || !var->isLocalVarDecl() || var->isStaticLocal() ||
             var->getDeclContext() != fn_ || it == assignments_.end())
      out.other = true;
    if (it != assignments_.end())
      work.append(it->second.begin(), it->second.end());
  }

  // The global table names[i] or table[i].text is an entry of, unless this
  // TU writes to it.
  const clang::VarDecl *readableTable(const clang::Expr *expr) const {
    const clang::VarDecl *var = tableOf(expr);
    if (!var || (!expr->getType().isConstQualified() &&
                 (writtenTables_.contains(var->getCanonicalDecl()) ||
                  expr->getType()->isArrayType())))
      return nullptr;
    return var;
  }

  // What a table's initializer holds: the literals summed up, and the
  // entries whose origin depends on something else. Flattened once: many
  // calls read one table.
  struct Table {
    bool other = false;
    bool percent = false;
    std::vector<const clang::Expr *> rest;
  };

  void entries(const clang::VarDecl *var, Origin &out,
               llvm::SmallVectorImpl<const clang::Expr *> &work) {
    auto [it, added] = tables_.try_emplace(var->getCanonicalDecl());
    Table &table = it->second;
    if (added)
      flatten(var, table);
    out.other = out.other || table.other;
    out.percent = out.percent || table.percent;
    work.append(table.rest.begin(), table.rest.end());
  }

  static void flatten(const clang::VarDecl *var, Table &table) {
    const clang::VarDecl *definition = nullptr;
    const clang::Expr *init = var->getAnyInitializer(definition);
    const auto *list =
        init ? llvm::dyn_cast<clang::InitListExpr>(init->IgnoreImplicit())
             : nullptr;
    if (!list) {
      table.other = true;
      return;
    }
    llvm::SmallVector<const clang::InitListExpr *, 8> lists{list};
    while (!lists.empty()) {
      const clang::InitListExpr *next = lists.pop_back_val();
      if (const clang::InitListExpr *semantic = next->getSemanticForm())
        next = semantic;
      for (const clang::Expr *entry : next->inits()) {
        const clang::Expr *value = entry->IgnoreImplicit();
        if (const auto *inner = llvm::dyn_cast<clang::InitListExpr>(value))
          lists.push_back(inner);
        else if (const auto *text = llvm::dyn_cast<clang::StringLiteral>(value))
          table.percent = table.percent || (text->getCharByteWidth() == 1 &&
                                            hasConversion(text->getString()));
        else if (isCharPointer(entry->getType()))
          table.rest.push_back(entry);
        else if (entry->getType()->isRecordType())
          table.other = true; // built by a constructor or copied
      }
    }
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
      for (uint32_t param : origin(args[*known]).params) {
        out_.num(kForward);
        out_.str(names_.key(fn_));
        out_.num(param);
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
    // Does the call hand arguments to the callee's list, and does the
    // caller have a list to hand on? An instantiation with an empty pack
    // hands on nothing, and is what the template is all the same.
    const ArgumentList list = argumentList(context_, callee);
    const ArgumentList own = argumentList(context_, fn_);
    const bool handsOnList =
        own && (own.pack || list.list ||
                (list.variadic && args.size() > callee->getNumParams()) ||
                (list.pack && callee->getNumParams() > *list.pack));
    const size_t count = std::min<size_t>(args.size(), callee->getNumParams());
    for (unsigned i = 0; i < count; ++i) {
      if (!isCharPointer(callee->getParamDecl(i)->getType()))
        continue;
      const Origin from = origin(args[i]);
      if (from.isLiteral()) {
        if (literals_
                .insert((key + "|" + llvm::Twine(2 * i + from.percent)).str())
                .second) {
          out_.num(kLiteral);
          out_.str(key);
          out_.num(i);
          out_.num(from.percent);
        }
        continue;
      }
      const llvm::ArrayRef<const clang::Expr *> later = args.drop_front(i + 1);
      uint32_t passed = static_cast<uint32_t>(
          llvm::count_if(later, [](const clang::Expr *arg) {
            return !llvm::isa<clang::CXXDefaultArgExpr>(arg);
          }));
      if (list.list)
        passed = kPassesList;
      else if (!list && i + 1 == callee->getNumParams())
        passed = 1;
      out_.num(kCall);
      out_.str(key);
      out_.num(i);
      out_.str(callee->getQualifiedNameAsString());
      out_.num(passed);
      out_.num(handsOnList ||
               (!from.params.empty() && passesOwnParameter(later)));
      out_.num(from.other);
      out_.num(from.percent);
      out_.num(from.params.size());
      for (uint32_t param : from.params)
        out_.num(param);
      out_.num(from.functions.size());
      for (const clang::FunctionDecl *function : from.functions)
        out_.str(names_.key(function));
      out_.str(names_.key(at_));
      out_.str(at_->getQualifiedNameAsString());
      out_.str(reportScope(at_));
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
  // What is being read: a function, or the declaration an initializer
  // belongs to, for which fn_ is null.
  const clang::NamedDecl *at_ = nullptr;
  const clang::FunctionDecl *fn_ = nullptr;
  Assignments assignments_;
  llvm::DenseSet<const clang::VarDecl *> escaped_;
  llvm::DenseMap<const clang::VarDecl *, Origin> origins_; // of locals
  llvm::DenseMap<const clang::VarDecl *, Table> tables_;
  llvm::DenseSet<const clang::VarDecl *> writtenTables_;
  llvm::StringSet<> visited_;
  llvm::StringSet<> literals_;
};

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

struct CallFact {
  uint32_t callee; // slot: a parameter of a function
  uint32_t passed;
  bool handsOn;
  bool other;
  bool percent;
  llvm::SmallVector<uint32_t, 1> params; // slots: the caller's parameters
  llvm::SmallVector<llvm::StringRef, 1> functions;
  llvm::StringRef calleeName;
  llvm::StringRef callerName;
  llvm::StringRef scope;
  llvm::StringRef site;
  llvm::StringRef text;
  // `other` only because no TU showed what one of `functions` returns.
  bool unseen = false;
};

class Analysis {
public:
  explicit Analysis(const FactCheckInput &input)
      : complete_(input.coverageComplete) {
    for (const CheckFacts *facts : input.tus)
      read(facts->bytes);
  }

  void run(std::vector<Diagnostic> &diagnostics) {
    settleReturns();
    linkOverrides();
    inferWrappers();
    for (const CallFact &call : calls_)
      if (call.passed == 0 && slots_[call.callee].wrapper)
        judge(call);
    for (auto &[identity, verdict] : verdicts_)
      if (verdict.rank != Harmless)
        diagnostics.push_back(std::move(verdict.diag));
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
        const uint32_t param = in.u32();
        if (in.ok())
          slots_[slot(fn, param)].wrapper = true;
        break;
      }
      case kCall:
        if (!readCall(in))
          return;
        break;
      case kLiteral: {
        const llvm::StringRef callee = in.str();
        const uint32_t param = in.u32();
        const bool percent = in.num() != 0;
        if (!in.ok())
          return;
        Slot &s = slots_[slot(callee, param)];
        s.literalText = true;
        s.literalPercent = percent || s.literalPercent;
        break;
      }
      case kReturns: {
        const llvm::StringRef fn = in.str();
        const bool literalOnly = in.num() != 0;
        if (!in.ok())
          return;
        auto [it, added] = returnsLiteral_.try_emplace(fn, literalOnly);
        if (!added)
          it->second = it->second && literalOnly;
        break;
      }
      case kOverride: {
        const llvm::StringRef method = in.str();
        const llvm::StringRef base = in.str();
        if (in.ok())
          overrides_.emplace_back(method, base);
        break;
      }
      default:
        return;
      }
    }
  }

  bool readCall(FactReader &in) {
    CallFact call;
    const llvm::StringRef callee = in.str();
    const uint32_t param = in.u32();
    call.calleeName = in.str();
    call.passed = in.u32();
    call.handsOn = in.num() != 0;
    call.other = in.num() != 0;
    call.percent = in.num() != 0;
    llvm::SmallVector<uint32_t, 1> params;
    for (uint64_t n = in.num(); n > 0 && in.ok(); --n)
      params.push_back(in.u32());
    for (uint64_t n = in.num(); n > 0 && in.ok(); --n)
      call.functions.push_back(in.str());
    const llvm::StringRef caller = in.str();
    call.callerName = in.str();
    call.scope = in.str();
    call.site = in.str();
    call.text = in.str();
    if (!in.ok())
      return false;
    call.callee = slot(callee, param);
    std::string identity =
        (caller + "|" + call.site + "|" + llvm::Twine(call.callee) + "|" +
         llvm::Twine(call.passed) + "|" + llvm::Twine(int(call.other)) +
         llvm::Twine(int(call.percent)) + llvm::Twine(int(call.handsOn)) +
         "|" + call.text)
            .str();
    for (uint32_t own : params) {
      call.params.push_back(slot(caller, own));
      identity += "|" + std::to_string(own);
    }
    for (llvm::StringRef function : call.functions)
      identity += "|" + function.str();
    // A header's calls are seen by every TU that includes it. Two calls
    // one macro makes have the same site.
    if (seen_.insert(identity).second) {
      slots_[call.callee].calls.push_back(
          static_cast<uint32_t>(calls_.size()));
      calls_.push_back(std::move(call));
    }
    return true;
  }

  // Replaces the functions a call's text comes from by what they return. A
  // virtual function returns what any of its overriders does.
  // One nobody indexed may return anything.
  void settleReturns() {
    std::map<llvm::StringRef, bool> results; // of an overridden method
    for (const auto &[method, base] : overrides_)
      if (auto it = returnsLiteral_.find(method); it != returnsLiteral_.end()) {
        auto [at, added] = results.try_emplace(base, it->second);
        at->second = at->second && it->second;
      }
    for (CallFact &call : calls_) {
      bool unseen = false;
      for (llvm::StringRef fn : call.functions) {
        auto own = returnsLiteral_.find(fn);
        auto overriders = results.find(fn);
        if (own == returnsLiteral_.end() && overriders == results.end())
          unseen = true;
        else if ((own != returnsLiteral_.end() && !own->second) ||
                 (overriders != results.end() && !overriders->second))
          call.other = true;
      }
      call.unseen = unseen && !call.other;
      call.other = call.other || unseen;
      if (!call.other && call.params.empty()) {
        Slot &s = slots_[call.callee];
        s.literalText = true;
        s.literalPercent = s.literalPercent || call.percent;
      }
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
        if (call.handsOn && slots_[call.callee].wrapper)
          for (uint32_t param : call.params) {
            changed = changed || !slots_[param].wrapper;
            slots_[param].wrapper = true;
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

  Incoming incoming(llvm::ArrayRef<uint32_t> params) const {
    Incoming out;
    llvm::DenseSet<uint32_t> visited(params.begin(), params.end());
    llvm::SmallVector<uint32_t, 8> work(params.begin(), params.end());
    const auto follow = [&](llvm::ArrayRef<uint32_t> slots) {
      for (uint32_t slot : slots)
        if (visited.insert(slot).second)
          work.push_back(slot);
    };
    const auto better = [&](const CallFact &call) {
      return !out.text || std::tie(call.unseen, call.site) <
                              std::tie(out.text->unseen, out.text->site);
    };
    while (!work.empty()) {
      const Slot &s = slots_[work.pop_back_val()];
      follow(s.overrides);
      // What a wrapper is given belongs with its arguments: a '%' is
      // expected, and a call without arguments is judged itself.
      if (s.wrapper) {
        out.literal = out.literal || s.literalText || !s.calls.empty();
        for (uint32_t id : s.calls)
          if (calls_[id].other && calls_[id].passed != 0 && better(calls_[id]))
            out.text = &calls_[id];
        continue;
      }
      out.literal = out.literal || s.literalText;
      out.percent = out.percent || s.literalPercent;
      for (uint32_t id : s.calls) {
        const CallFact &call = calls_[id];
        if (call.other && better(call))
          out.text = &call;
        out.percent = out.percent || call.percent;
        follow(call.params);
      }
    }
    return out;
  }

  // A header's static function has a copy in every TU, and each copy its
  // own callers: the worst of them is reported, and a copy nothing calls
  // says nothing beside one with harmless callers.
  enum Rank { Uncalled, Harmless, Unproven, Wrong };
  struct Verdict {
    Rank rank = Uncalled;
    Diagnostic diag;
  };

  // Whether the text a call passes is known not to be a literal.
  [[nodiscard]] bool isProven(const CallFact &call) const {
    return call.other && !(call.unseen && !complete_);
  }

  void judge(const CallFact &call) {
    Verdict verdict;
    std::string why;
    if (isProven(call)) {
      verdict.rank = Wrong;
    } else {
      // The caller hands its own parameter on.
      const Incoming from = incoming(call.params);
      const std::string handed = " " + quoted(call.text) +
                                 " is a parameter of " + call.callerName.str();
      if (from.text && (isProven(*from.text) || !from.percent)) {
        why = handed + ", and " + from.text->callerName.str() +
              " passes it " + quoted(from.text->text) + " at " +
              from.text->site.str() + ".";
        verdict.rank = isProven(*from.text) ? Wrong : Unproven;
      } else if (from.percent) {
        why = handed + ", and a caller passes it a literal that holds a '%'.";
        verdict.rank = Wrong;
      } else if (call.other) {
        verdict.rank = Unproven;
      } else if (llvm::all_of(call.params, [&](uint32_t param) {
                   return slots_[param].wrapper;
                 })) {
        return;
      } else if (from.literal) {
        verdict.rank = Harmless; // every caller passes plain literal text
      } else {
        why = handed + ", which nothing indexed calls.";
      }
    }
    if (verdict.rank == Unproven)
      why += " Not proven: a translation unit failed to parse, and may "
             "define the function that returns the text.";
    Diagnostic &diag = verdict.diag;
    diag.note = verdict.rank != Wrong;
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
    diag.scope = call.scope.str();
    Verdict &kept = verdicts_[call.site.str() + "|" + call.calleeName.str() +
                              "|" + call.text.str()];
    if (kept.diag.message.empty() || verdict.rank > kept.rank ||
        (verdict.rank == kept.rank && diag.message < kept.diag.message))
      kept = std::move(verdict);
  }

  static std::string quoted(llvm::StringRef text) {
    return "'" + text.str() + "'";
  }

  bool complete_;
  std::vector<Slot> slots_;
  llvm::StringMap<uint32_t> slotOf_;
  std::vector<CallFact> calls_;
  llvm::StringSet<> seen_;
  std::map<std::string, Verdict> verdicts_;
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

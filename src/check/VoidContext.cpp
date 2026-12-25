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

#include "vycor/check/VoidContext.h"

#include "vycor/check/FactAst.h"
#include "vycor/check/GlobalIndex.h"

#include "clang/AST/RecordLayout.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>

namespace vycor {

namespace {

// ---------------------------------------------------------------------------
// The facts. A <type> is str key, str name (as written). A key names what a
// pointer points to: a record's USR, with a '*' in front for each further
// level of indirection.
//
//   Casts     str fn, num param, <type>, str fnName, str site
//   Unclear   str fn, num param
//               casts to several types, is assigned, or offsets the pointer
//   HandsOn   str fn, num param, str callee, num calleeParam
//   Direct    str callee, num param, <type>, str scope, str callerName,
//             str site
//   Register  str registrar, num fnArg, num contextArg, str fn, <type>,
//             str scope, str callerName, str site
//   Stores    str fnField, str contextField, str fn, <type>, str scope,
//             str callerName, str site
//               both fields of one object
//   Invokes   str registrar, num fnParam, num contextParam, num position
//               the registrar calls the one with the other
//   Keeps     str registrar, num fnParam, num contextParam, str fnField,
//             str contextField
//   Relays    str registrar, num fnParam, num contextParam, str callee,
//             num fnArg, num contextArg
//   FieldCall str fnField, str contextField, num position
//   Layout    str key, num raw, str firstField, num n, n * str key
//               the types at offset zero of a record, itself excluded; raw
//               storage starts with bytes and may hold anything
// ---------------------------------------------------------------------------

enum RecordKind : uint32_t {
  kCasts = 1,
  kUnclear,
  kHandsOn,
  kDirect,
  kRegister,
  kStores,
  kInvokes,
  kKeeps,
  kRelays,
  kFieldCall,
  kLayout,
};

// The library functions that call a function with a context. The
// function's own parameter that receives it is `position`.
struct KnownRegistrar {
  const char *key;
  uint32_t fnArg;
  uint32_t contextArg;
  uint32_t position;
};

constexpr KnownRegistrar kKnownRegistrars[] = {
    {"c:@F@pthread_create", 2, 3, 0},
    {"c:@F@thrd_create", 1, 2, 0},
    {"c:@F@qsort", 3, 0, 0},
    {"c:@F@qsort", 3, 0, 1},
    {"c:@F@qsort_r", 3, 0, 0},
    {"c:@F@qsort_r", 3, 0, 1},
    {"c:@F@qsort_r", 3, 4, 2},
    {"c:@F@bsearch", 4, 0, 0},
    {"c:@F@bsearch", 4, 1, 1},
    {"c:@F@request_irq", 1, 4, 1},
    {"c:@F@request_threaded_irq", 1, 5, 1},
    {"c:@F@request_threaded_irq", 2, 5, 1},
    {"c:@F@devm_request_irq", 2, 5, 1},
    {"c:@F@devm_request_threaded_irq", 2, 6, 1},
    {"c:@F@devm_request_threaded_irq", 3, 6, 1},
    {"c:@F@devm_add_action", 1, 2, 0},
    {"c:@F@kthread_create_on_node", 0, 1, 0},
    {"c:@F@sqlite3_exec", 2, 3, 0},
    {"c:@F@g_thread_new", 1, 2, 0},
    {"c:@F@g_idle_add", 0, 1, 0},
    {"c:@F@g_timeout_add", 1, 2, 0},
    {"c:@F@SDL_CreateThread", 0, 2, 0},
};

bool isVoidPointer(clang::QualType type) {
  return !type.isNull() && type->isVoidPointerType();
}

struct Pointee {
  std::string key; // "" when it is not a record, or a pointer to one
  std::string name;
  const clang::RecordDecl *record = nullptr;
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
    // Tables of { function, context } at namespace scope, and calls.
    forEachInitializer(context_, [&](const clang::NamedDecl *at,
                                     const clang::Expr *init) {
      start(at, nullptr);
      forEachStmt(init, [&](const clang::Stmt *stmt) { read(stmt); });
    });
  }

private:
  // ---- types ----------------------------------------------------------

  Pointee pointeeOf(clang::QualType type) {
    Pointee out;
    const auto *pointer = type->getAs<clang::PointerType>();
    if (!pointer)
      return out;
    clang::QualType to = context_.getBaseElementType(pointer->getPointeeType());
    std::string levels;
    while (const auto *next = to->getAs<clang::PointerType>()) {
      levels += '*';
      to = context_.getBaseElementType(next->getPointeeType());
    }
    const auto *record = to->getAs<clang::RecordType>();
    if (!record)
      return out;
    out.record = record->getDecl();
    if (out.record->isDependentContext())
      return out;
    const llvm::StringRef key = names_.key(out.record);
    if (key.empty())
      return out;
    out.key = levels + key.str();
    out.name = type.getUnqualifiedType().getAsString(
        context_.getPrintingPolicy());
    layout(out.record);
    return out;
  }

  // The type of the object a void * expression was made from.
  Pointee sourceOf(const clang::Expr *expr) {
    if (const clang::Expr *value = resolve(expr);
        !value || value->isValueDependent() ||
        value->isNullPointerConstant(
            context_, clang::Expr::NPC_ValueDependentIsNotNull))
      return {};
    while (expr) {
      expr = expr->IgnoreParens();
      const clang::QualType type = expr->getType();
      if (type->isPointerType() && !isVoidPointer(type))
        return pointeeOf(type);
      const auto *cast = llvm::dyn_cast<clang::CastExpr>(expr);
      if (!cast)
        break;
      expr = cast->getSubExpr();
    }
    return {};
  }

  void type(const Pointee &pointee) {
    out_.str(pointee.key);
    out_.str(pointee.name);
  }

  void layout(const clang::RecordDecl *record) {
    record = record->getDefinition();
    if (!record || record->isInvalidDecl() || record->isDependentContext())
      return;
    const llvm::StringRef key = names_.key(record);
    if (key.empty() || !layouts_.insert(key).second)
      return;
    std::vector<std::string> inside;
    // A type without members is a unit of storage: nothing is read as it.
    const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record);
    bool raw = cxx ? cxx->isEmpty() : record->field_empty();
    std::string first;
    llvm::DenseSet<const clang::RecordDecl *> seen;
    atOffsetZero(record, inside, raw, first, seen);
    std::sort(inside.begin(), inside.end());
    inside.erase(std::unique(inside.begin(), inside.end()), inside.end());
    out_.num(kLayout);
    out_.str(key);
    out_.num(raw);
    out_.str(first);
    out_.num(inside.size());
    for (const std::string &other : inside)
      out_.str(other);
  }

  void atOffsetZero(const clang::RecordDecl *record,
                    std::vector<std::string> &inside, bool &raw,
                    std::string &first,
                    llvm::DenseSet<const clang::RecordDecl *> &seen) {
    record = record->getDefinition();
    if (!record || record->isInvalidDecl() || !seen.insert(record).second)
      return;
    const clang::ASTRecordLayout &layout =
        context_.getASTRecordLayout(record);
    if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record))
      for (const clang::CXXBaseSpecifier &spec : cxx->bases()) {
        const auto *base = spec.getType()->getAsCXXRecordDecl();
        if (!base || !base->getDefinition())
          continue;
        const clang::CharUnits offset =
            spec.isVirtual() ? layout.getVBaseClassOffset(base)
                             : layout.getBaseClassOffset(base);
        if (!offset.isZero())
          continue;
        inside.push_back(names_.key(base).str());
        atOffsetZero(base, inside, raw, first, seen);
      }
    for (const clang::FieldDecl *field : record->fields()) {
      if (field->isBitField() ||
          layout.getFieldOffset(field->getFieldIndex()) != 0)
        continue;
      const clang::QualType written = field->getType();
      // A marker such as __u8 group_begin[0] holds nothing.
      const clang::CharUnits size = context_.getTypeSizeInChars(written);
      if (size.isZero())
        continue;
      const clang::QualType element = context_.getBaseElementType(written);
      if (first.empty())
        first = field->getNameAsString() + ":" +
                written.getCanonicalType().getUnqualifiedType().getAsString();
      if (element->isCharType() || element->isStdByteType()) {
        raw = raw || (written->isArrayType() && size * 2 >= layout.getSize());
        continue;
      }
      clang::QualType to = element;
      std::string levels;
      while (const auto *next = to->getAs<clang::PointerType>()) {
        levels += '*';
        to = context_.getBaseElementType(next->getPointeeType());
      }
      const auto *type = to->getAs<clang::RecordType>();
      if (!type)
        continue;
      if (const llvm::StringRef key = names_.key(type->getDecl());
          !key.empty())
        inside.push_back(levels + key.str());
      if (levels.empty())
        atOffsetZero(type->getDecl(), inside, raw, first, seen);
    }
  }

  // ---- expressions ----------------------------------------------------

  // A local variable with one value stands for that value.
  const clang::Expr *resolve(const clang::Expr *expr) const {
    for (unsigned depth = 0; expr && depth < 8; ++depth) {
      expr = stripCasts(expr);
      const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr);
      if (!ref)
        return expr;
      auto it = values_.find(ref->getDecl());
      if (it == values_.end() || !it->second)
        return expr;
      expr = it->second;
    }
    return expr;
  }

  // The function an expression names: f, &f, or a lambda without captures.
  const clang::FunctionDecl *functionIn(const clang::Expr *expr) const {
    expr = stripCasts(expr);
    if (const auto *op = llvm::dyn_cast_or_null<clang::UnaryOperator>(expr);
        op && (op->getOpcode() == clang::UO_AddrOf ||
               op->getOpcode() == clang::UO_Plus))
      expr = stripCasts(op->getSubExpr());
    if (const auto *call =
            llvm::dyn_cast_or_null<clang::CXXMemberCallExpr>(expr)) {
      const auto *conversion =
          llvm::dyn_cast_or_null<clang::CXXConversionDecl>(
              call->getMethodDecl());
      if (!conversion || !conversion->isLambdaToBlockPointerConversion()) {
        if (!conversion || !conversion->getParent()->isLambda())
          return nullptr;
        return conversion->getParent()->getLambdaCallOperator();
      }
      return nullptr;
    }
    if (const auto *lambda = llvm::dyn_cast_or_null<clang::LambdaExpr>(expr))
      return lambda->getCallOperator();
    const auto *ref = llvm::dyn_cast_or_null<clang::DeclRefExpr>(expr);
    const auto *fn =
        ref ? llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl()) : nullptr;
    const auto *method = llvm::dyn_cast_or_null<clang::CXXMethodDecl>(fn);
    return method && method->isInstance() ? nullptr : fn;
  }

  std::optional<uint32_t> ownParameter(const clang::Expr *expr) const {
    expr = resolve(expr);
    const auto *ref = llvm::dyn_cast_or_null<clang::DeclRefExpr>(expr);
    const auto *param =
        ref ? llvm::dyn_cast<clang::ParmVarDecl>(ref->getDecl()) : nullptr;
    if (!param || param->getDeclContext() != fn_ || changed_.contains(param))
      return std::nullopt;
    return param->getFunctionScopeIndex();
  }

  const clang::MemberExpr *fieldIn(const clang::Expr *expr) const {
    expr = resolve(expr);
    const auto *member = llvm::dyn_cast_or_null<clang::MemberExpr>(expr);
    return member && llvm::isa<clang::FieldDecl>(member->getMemberDecl())
               ? member
               : nullptr;
  }

  // Whether two expressions name the same object.
  bool same(const clang::Expr *a, const clang::Expr *b,
            unsigned depth = 0) const {
    a = stripCasts(a);
    b = stripCasts(b);
    if (!a || !b || depth > 16 || a->getStmtClass() != b->getStmtClass())
      return false;
    if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(a))
      return ref->getDecl() == llvm::cast<clang::DeclRefExpr>(b)->getDecl();
    if (llvm::isa<clang::CXXThisExpr>(a))
      return true;
    if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(a)) {
      const auto *other = llvm::cast<clang::MemberExpr>(b);
      return member->getMemberDecl() == other->getMemberDecl() &&
             same(member->getBase(), other->getBase(), depth + 1);
    }
    if (const auto *index = llvm::dyn_cast<clang::ArraySubscriptExpr>(a)) {
      const auto *other = llvm::cast<clang::ArraySubscriptExpr>(b);
      return same(index->getBase(), other->getBase(), depth + 1) &&
             same(index->getIdx(), other->getIdx(), depth + 1);
    }
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(a)) {
      const auto *other = llvm::cast<clang::UnaryOperator>(b);
      return op->getOpcode() == other->getOpcode() &&
             !op->isIncrementDecrementOp() &&
             same(op->getSubExpr(), other->getSubExpr(), depth + 1);
    }
    if (const auto *number = llvm::dyn_cast<clang::IntegerLiteral>(a))
      return llvm::APInt::isSameValue(
          number->getValue(), llvm::cast<clang::IntegerLiteral>(b)->getValue());
    return false;
  }

  // ---- functions ------------------------------------------------------

  struct Assignment {
    const clang::MemberExpr *field;
    const clang::Expr *value;
    const clang::Stmt *branch; // null when always reached
  };

  void start(const clang::NamedDecl *at, const clang::FunctionDecl *fn) {
    at_ = at;
    fn_ = fn;
    values_.clear();
    changed_.clear();
    fieldWrites_.clear();
    casts_.clear();
    conditional_.clear();
    guards_.clear();
    tests_.clear();
    firsts_.clear();
  }

  void function(const clang::FunctionDecl *fn) {
    start(fn, fn);
    // Another TU may only see these types declared.
    if (context_.getSourceManager().isWrittenInMainFile(
            context_.getSourceManager().getExpansionLoc(fn->getLocation())))
      for (const clang::ParmVarDecl *param : fn->parameters())
        pointeeOf(param->getType());
    forEachStmt(fn, [&](const clang::Stmt *stmt) { survey(stmt); });
    for (const auto &[condition, at] : tests_)
      guardedBy(condition, at, 0);
    forEachStmt(fn, [&](const clang::Stmt *stmt) { read(stmt); });
    parameterCasts();
    storedPairs();
  }

  // First pass: what each local holds, which parameters change, and what
  // only runs under a condition.
  void survey(const clang::Stmt *stmt) {
    if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt))
      for (const clang::Decl *decl : decls->decls())
        if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl))
          if (var->hasInit() && var->hasLocalStorage())
            values_.try_emplace(var, var->getInit());
    const auto change = [&](const clang::Expr *target,
                            const clang::Expr *value) {
      const clang::VarDecl *var = variableIn(target);
      if (!var || !var->hasLocalStorage())
        return; // others are written elsewhere too
      if (llvm::isa<clang::ParmVarDecl>(var)) {
        changed_.insert(var);
        return;
      }
      // A second value leaves the variable unknown.
      auto [it, added] = values_.try_emplace(var, value);
      if (!added && it->second) {
        firsts_.try_emplace(var, it->second);
        it->second = nullptr;
      }
    };
    forEachWrite(stmt, change);
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      if (op->isCompoundAssignmentOp())
        change(op->getLHS(), nullptr);
    } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      if (op->isIncrementDecrementOp())
        change(op->getSubExpr(), nullptr);
    }
    conditions(stmt);
  }

  // A function that looks at another parameter first may cast this one to
  // what that parameter says it is.
  void conditions(const clang::Stmt *stmt) {
    const auto under = [&](const clang::Stmt *branch) {
      if (branch)
        conditional_[branch] = branch;
    };
    if (auto it = conditional_.find(stmt); it != conditional_.end()) {
      const clang::Stmt *branch = it->second;
      for (const clang::Stmt *child : stmt->children())
        if (child)
          conditional_[child] = branch;
    }
    const clang::Expr *condition = nullptr;
    if (const auto *test = llvm::dyn_cast<clang::IfStmt>(stmt)) {
      condition = test->getCond();
      under(test->getThen());
      under(test->getElse());
    } else if (const auto *cases = llvm::dyn_cast<clang::SwitchStmt>(stmt)) {
      condition = cases->getCond();
      under(cases->getBody());
    } else if (const auto *loop = llvm::dyn_cast<clang::WhileStmt>(stmt)) {
      under(loop->getBody());
    } else if (const auto *loop = llvm::dyn_cast<clang::ForStmt>(stmt)) {
      under(loop->getBody());
    } else if (const auto *pick =
                   llvm::dyn_cast<clang::AbstractConditionalOperator>(stmt)) {
      under(pick->getTrueExpr());
      under(pick->getFalseExpr());
    } else if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt);
               op && op->isLogicalOp()) {
      under(op->getRHS());
    }
    if (!condition)
      return;
    // What the test looks at, when the code after it depends on it.
    bool leaves = false;
    forEachStmt(stmt, [&](const clang::Stmt *inner) {
      leaves = leaves || isExit(inner);
    });
    if (leaves)
      tests_.emplace_back(condition, stmt->getBeginLoc());
  }

  // The parameters a test looks at, through locals that hold one value.
  void guardedBy(const clang::Expr *condition, clang::SourceLocation at,
                 unsigned depth) {
    forEachStmt(condition, [&](const clang::Stmt *inner) {
      const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(inner);
      if (!ref)
        return;
      if (const auto *param =
              llvm::dyn_cast<clang::ParmVarDecl>(ref->getDecl())) {
        guards_.try_emplace(param, at);
        return;
      }
      auto it = values_.find(ref->getDecl());
      if (it != values_.end() && it->second && depth < 4)
        guardedBy(it->second, at, depth + 1);
    });
  }

  // Whether the function may decide, by something else than the parameter
  // itself, whether to come here.
  bool depends(const clang::Stmt *stmt, uint32_t index) const {
    if (conditional_.contains(stmt))
      return true;
    for (const auto &[param, at] : guards_)
      if (param->getFunctionScopeIndex() != index &&
          context_.getSourceManager().isBeforeInTranslationUnit(
              at, stmt->getBeginLoc()))
        return true;
    return false;
  }

  void read(const clang::Stmt *stmt) {
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
      if (const clang::FunctionDecl *callee = calleeOf(call)) {
        if (!isDispatched(call))
          readCall(call, callee, argumentsOf(call, callee));
      } else {
        callThroughPointer(call, {call->getArgs(), call->getNumArgs()});
      }
    } else if (const auto *made =
                   llvm::dyn_cast<clang::CXXConstructExpr>(stmt)) {
      readCall(made, made->getConstructor(),
               {made->getArgs(), made->getNumArgs()});
    } else if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(stmt)) {
      readCast(cast);
    } else if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      if (op->getOpcode() == clang::BO_Assign) {
        if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(
                op->getLHS()->IgnoreParens()))
          if (llvm::isa<clang::FieldDecl>(member->getMemberDecl()))
            fieldWrites_.push_back(
                {member, op->getRHS(), conditional_.lookup(op)});
      } else if (op->isAdditiveOp()) {
        offsetFrom(op->getLHS());
        offsetFrom(op->getRHS());
      } else if (op->isCompoundAssignmentOp()) {
        moved(op->getLHS());
      }
    } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      if (op->isIncrementDecrementOp())
        moved(op->getSubExpr());
    } else if (const auto *index =
                   llvm::dyn_cast<clang::ArraySubscriptExpr>(stmt)) {
      const auto *at = llvm::dyn_cast<clang::IntegerLiteral>(
          index->getIdx()->IgnoreParenImpCasts());
      if (!at || at->getValue() != 0)
        offsetFrom(index->getBase());
    } else if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(stmt)) {
      initializer(list);
    }
  }

  // (struct header *)p - 1: the object is not at the address passed.
  void offsetFrom(const clang::Expr *expr) {
    if (!expr->getType()->isPointerType())
      return;
    if (const auto param = ownParameter(expr))
      casts_[*param].unclear = true;
  }

  // A *a = (A *)p; --a;
  void moved(const clang::Expr *target) {
    if (const clang::VarDecl *var = variableIn(target))
      if (auto it = firsts_.find(var); it != firsts_.end())
        offsetFrom(it->second);
  }

  void readCast(const clang::CastExpr *cast) {
    if (!isVoidPointer(cast->getSubExpr()->getType()) ||
        !cast->getType()->isPointerType() || isVoidPointer(cast->getType()))
      return;
    const auto param = ownParameter(cast->getSubExpr());
    if (!param)
      return;
    ParameterCast &seen = casts_[*param];
    const Pointee to = pointeeOf(cast->getType());
    seen.unclear = seen.unclear || to.key.empty() ||
                   (!seen.to.key.empty() && seen.to.key != to.key);
    if (seen.to.key.empty())
      seen.to = to;
    if (!seen.at.isValid() && !depends(cast, *param))
      seen.at = cast->getBeginLoc();
  }

  void parameterCasts() {
    std::vector<uint32_t> params;
    for (const auto &entry : casts_)
      params.push_back(entry.first);
    std::sort(params.begin(), params.end());
    for (uint32_t param : params) {
      const ParameterCast &cast = casts_[param];
      const bool unclear = cast.unclear || !cast.at.isValid();
      out_.num(unclear ? kUnclear : kCasts);
      out_.str(names_.key(fn_));
      out_.num(param);
      if (unclear)
        continue;
      type(cast.to);
      out_.str(fn_->getQualifiedNameAsString());
      out_.str(names_.at(cast.at));
    }
  }

  void caller(clang::SourceLocation loc) {
    out_.str(reportScope(at_));
    out_.str(at_->getQualifiedNameAsString());
    out_.str(names_.at(loc));
  }

  void readCall(const clang::Expr *call, const clang::FunctionDecl *callee,
                llvm::ArrayRef<const clang::Expr *> args) {
    const llvm::StringRef key = names_.key(callee);
    if (key.empty())
      return;
    const size_t count = std::min<size_t>(args.size(), callee->getNumParams());
    const bool system = names_.inSystemHeader(callee->getLocation());
    for (unsigned i = 0; i < count; ++i) {
      if (!isVoidPointer(callee->getParamDecl(i)->getType()))
        continue;
      const Pointee from = sourceOf(args[i]);
      if (!system) {
        if (!from.key.empty()) {
          out_.num(kDirect);
          out_.str(key);
          out_.num(i);
          type(from);
          caller(call->getBeginLoc());
        } else if (const auto param = ownParameter(args[i])) {
          if (!depends(call, *param)) {
            out_.num(kHandsOn);
            out_.str(names_.key(fn_));
            out_.num(*param);
            out_.str(key);
            out_.num(i);
          }
        }
      }
      for (unsigned j = 0; j < count; ++j) {
        if (j == i || !takesFunction(callee->getParamDecl(j)->getType()))
          continue;
        const clang::FunctionDecl *target = functionIn(resolve(args[j]));
        const llvm::StringRef targetKey = names_.key(target);
        if (!targetKey.empty() && !from.key.empty()) {
          out_.num(kRegister);
          out_.str(key);
          out_.num(j);
          out_.num(i);
          out_.str(targetKey);
          type(from);
          caller(call->getBeginLoc());
          continue;
        }
        const auto fnParam = ownParameter(args[j]);
        const auto contextParam = ownParameter(args[i]);
        if (fnParam && contextParam) {
          out_.num(kRelays);
          out_.str(names_.key(fn_));
          out_.num(*fnParam);
          out_.num(*contextParam);
          out_.str(key);
          out_.num(j);
          out_.num(i);
        }
      }
    }
  }

  static bool takesFunction(clang::QualType type) {
    return type->isFunctionPointerType() || type->isFunctionReferenceType();
  }

  void callThroughPointer(const clang::CallExpr *call,
                          llvm::ArrayRef<const clang::Expr *> args) {
    const clang::Expr *callee = stripCasts(call->getCallee());
    while (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(callee)) {
      if (op->getOpcode() != clang::UO_Deref)
        break;
      callee = stripCasts(op->getSubExpr()); // (*fn)(context)
    }
    const auto fnParam = ownParameter(callee);
    const clang::MemberExpr *fnField = fnParam ? nullptr : fieldIn(callee);
    if (!fnParam && !fnField)
      return;
    for (unsigned i = 0; i < args.size(); ++i) {
      if (!isVoidPointer(args[i]->getType()))
        continue;
      if (fnParam) {
        if (const auto contextParam = ownParameter(args[i])) {
          out_.num(kInvokes);
          out_.str(names_.key(fn_));
          out_.num(*fnParam);
          out_.num(*contextParam);
          out_.num(i);
        }
        continue;
      }
      const clang::MemberExpr *contextField = fieldIn(args[i]);
      if (!contextField || !same(fnField->getBase(), contextField->getBase()))
        continue;
      const std::string pair = (names_.key(fnField->getMemberDecl()) + "|" +
                                names_.key(contextField->getMemberDecl()) +
                                "|" + llvm::Twine(i))
                                   .str();
      if (!fieldCalls_.insert(pair).second)
        continue;
      out_.num(kFieldCall);
      out_.str(names_.key(fnField->getMemberDecl()));
      out_.str(names_.key(contextField->getMemberDecl()));
      out_.num(i);
    }
  }

  // x->run = f; x->context = p; in one function. When both are written
  // more than once, or one under a condition the other does not share, which
  // two belong together is not known.
  void storedPairs() {
    const auto alone = [&](const Assignment &write) {
      return std::count_if(
                 fieldWrites_.begin(), fieldWrites_.end(),
                 [&](const Assignment &other) {
                   return other.field->getMemberDecl() ==
                              write.field->getMemberDecl() &&
                          same(other.field->getBase(), write.field->getBase());
                 }) == 1;
    };
    for (const Assignment &run : fieldWrites_) {
      if (!run.field->getType()->isFunctionPointerType())
        continue;
      const bool oneRun = alone(run);
      for (const Assignment &context : fieldWrites_) {
        if (!isVoidPointer(context.field->getType()) ||
            !same(run.field->getBase(), context.field->getBase()))
          continue;
        const bool oneContext = alone(context);
        const bool together = run.branch == context.branch || !run.branch ||
                              !context.branch;
        if ((oneRun && oneContext && together) || (oneRun && !run.branch) ||
            (oneContext && !context.branch))
          pair(run.field->getMemberDecl(), run.value,
               context.field->getMemberDecl(), context.value);
      }
    }
  }

  void initializer(const clang::InitListExpr *list) {
    if (const clang::InitListExpr *semantic = list->getSemanticForm())
      list = semantic;
    const auto *record = list->getType()->getAsRecordDecl();
    if (!record || record->isUnion())
      return;
    std::vector<std::pair<const clang::FieldDecl *, const clang::Expr *>>
        inits;
    unsigned at = 0;
    if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record))
      at = cxx->getNumBases();
    for (const clang::FieldDecl *field : record->fields()) {
      if (field->isBitField() && !field->getDeclName())
        continue;
      if (at >= list->getNumInits())
        break;
      inits.emplace_back(field, list->getInit(at++));
    }
    for (const auto &[run, value] : inits)
      if (run->getType()->isFunctionPointerType())
        for (const auto &[context, contextValue] : inits)
          if (isVoidPointer(context->getType()))
            pair(run, value, context, contextValue);
  }

  void pair(const clang::ValueDecl *fnField, const clang::Expr *fnValue,
            const clang::ValueDecl *contextField,
            const clang::Expr *contextValue) {
    const llvm::StringRef fnKey = names_.key(fnField);
    const llvm::StringRef contextKey = names_.key(contextField);
    if (fnKey.empty() || contextKey.empty())
      return;
    if (const clang::FunctionDecl *target = functionIn(resolve(fnValue))) {
      const Pointee from = sourceOf(contextValue);
      if (from.key.empty() || names_.key(target).empty())
        return;
      out_.num(kStores);
      out_.str(fnKey);
      out_.str(contextKey);
      out_.str(names_.key(target));
      type(from);
      caller(contextValue->getBeginLoc());
      return;
    }
    if (!fn_)
      return;
    const auto fnParam = ownParameter(fnValue);
    const auto contextParam = ownParameter(contextValue);
    if (!fnParam || !contextParam)
      return;
    out_.num(kKeeps);
    out_.str(names_.key(fn_));
    out_.num(*fnParam);
    out_.num(*contextParam);
    out_.str(fnKey);
    out_.str(contextKey);
  }

  struct ParameterCast {
    Pointee to;
    clang::SourceLocation at; // of a cast that is always reached
    bool unclear = false;
  };

  clang::ASTContext &context_;
  FactNames names_;
  FactWriter &out_;
  // What is being read: a function, or the declaration an initializer
  // belongs to, for which fn_ is null.
  const clang::NamedDecl *at_ = nullptr;
  const clang::FunctionDecl *fn_ = nullptr;
  // Code that only runs under a condition, with the innermost branch it is
  // in, and the parameters tested before the function goes on, with where.
  llvm::DenseMap<const clang::Stmt *, const clang::Stmt *> conditional_;
  llvm::DenseMap<const clang::ParmVarDecl *, clang::SourceLocation> guards_;
  std::vector<std::pair<const clang::Expr *, clang::SourceLocation>> tests_;
  // The one value of a local, or null when it has several.
  llvm::DenseMap<const clang::ValueDecl *, const clang::Expr *> values_;
  // What a local with several values held at first.
  llvm::DenseMap<const clang::ValueDecl *, const clang::Expr *> firsts_;
  llvm::DenseSet<const clang::ValueDecl *> changed_;
  std::vector<Assignment> fieldWrites_;
  llvm::DenseMap<uint32_t, ParameterCast> casts_;
  llvm::StringSet<> visited_;
  llvm::StringSet<> layouts_;
  llvm::StringSet<> fieldCalls_;
};

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

struct TypeFact {
  llvm::StringRef key;
  llvm::StringRef name;
};

struct CastFact {
  TypeFact type;
  llvm::StringRef fnName;
  llvm::StringRef site;
  bool unclear = false;
};

struct LayoutFact {
  bool raw = false;
  llvm::StringRef first;
  std::vector<llvm::StringRef> inside;
};

// A typed pointer given to a function, or kept beside one.
struct GivenFact {
  enum How { Direct, Register, Stores } how;
  llvm::StringRef a; // Direct: the callee; Register: the registrar;
                     // Stores: the function's field
  llvm::StringRef b; // Stores: the context's field
  uint32_t fnArg = 0;
  uint32_t contextArg = 0;
  llvm::StringRef target; // Register, Stores: the function given
  TypeFact type;
  llvm::StringRef scope;
  llvm::StringRef callerName;
  llvm::StringRef site;
};

class Analysis {
public:
  explicit Analysis(const FactCheckInput &input) {
    for (const KnownRegistrar &known : kKnownRegistrars)
      positions_[parameterPair(known.key, known.fnArg, known.contextArg)]
          .insert(known.position);
    for (const CheckFacts *facts : input.tus)
      read(facts->bytes);
  }

  void run(std::vector<Diagnostic> &diagnostics) {
    settleHandsOn();
    settleRegistrars();
    for (const GivenFact &given : given_) {
      if (given.how == GivenFact::Direct) {
        judge(given, given.a, given.contextArg, diagnostics);
        continue;
      }
      const std::set<uint32_t> *positions = nullptr;
      if (given.how == GivenFact::Register) {
        auto it = positions_.find(
            parameterPair(given.a, given.fnArg, given.contextArg));
        positions = it == positions_.end() ? nullptr : &it->second;
      } else {
        auto it = fieldCalls_.find((given.a + "|" + given.b).str());
        positions = it == fieldCalls_.end() ? nullptr : &it->second;
      }
      if (positions)
        for (uint32_t position : *positions)
          // qsort hands its elements to both parameters: one mistake.
          if (judge(given, given.target, position, diagnostics))
            break;
    }
  }

private:
  static std::string parameter(llvm::StringRef fn, uint32_t index) {
    return (fn + "#" + llvm::Twine(index)).str();
  }
  static std::string parameterPair(llvm::StringRef fn, uint32_t a,
                                   uint32_t b) {
    return (fn + "#" + llvm::Twine(a) + "#" + llvm::Twine(b)).str();
  }

  static TypeFact readType(FactReader &in) {
    TypeFact out;
    out.key = in.str();
    out.name = in.str();
    return out;
  }

  void read(llvm::StringRef bytes) {
    FactReader in(bytes);
    while (in.more()) {
      const uint32_t kind = in.u32();
      switch (kind) {
      case kCasts:
      case kUnclear: {
        const llvm::StringRef fn = in.str();
        const uint32_t param = in.u32();
        CastFact cast;
        cast.unclear = kind == kUnclear;
        if (!cast.unclear) {
          cast.type = readType(in);
          cast.fnName = in.str();
          cast.site = in.str();
        }
        if (!in.ok())
          return;
        auto [it, added] = casts_.try_emplace(parameter(fn, param), cast);
        if (!added && (cast.unclear || it->second.type.key != cast.type.key))
          it->second.unclear = true;
        break;
      }
      case kHandsOn: {
        const llvm::StringRef fn = in.str();
        const uint32_t param = in.u32();
        const llvm::StringRef callee = in.str();
        const uint32_t to = in.u32();
        if (in.ok())
          handsOn_[parameter(fn, param)].insert(parameter(callee, to));
        break;
      }
      case kDirect:
      case kRegister:
      case kStores: {
        GivenFact given;
        given.how = kind == kDirect     ? GivenFact::Direct
                    : kind == kRegister ? GivenFact::Register
                                        : GivenFact::Stores;
        given.a = in.str();
        if (kind == kDirect) {
          given.contextArg = in.u32();
        } else if (kind == kRegister) {
          given.fnArg = in.u32();
          given.contextArg = in.u32();
        } else {
          given.b = in.str();
        }
        if (kind != kDirect)
          given.target = in.str();
        given.type = readType(in);
        given.scope = in.str();
        given.callerName = in.str();
        given.site = in.str();
        if (!in.ok())
          return;
        given_.push_back(given);
        break;
      }
      case kInvokes: {
        const llvm::StringRef fn = in.str();
        const uint32_t fnParam = in.u32();
        const uint32_t contextParam = in.u32();
        const uint32_t position = in.u32();
        if (in.ok())
          positions_[parameterPair(fn, fnParam, contextParam)].insert(
              position);
        break;
      }
      case kKeeps: {
        const llvm::StringRef fn = in.str();
        const uint32_t fnParam = in.u32();
        const uint32_t contextParam = in.u32();
        const llvm::StringRef fnField = in.str();
        const llvm::StringRef contextField = in.str();
        if (in.ok())
          keeps_.emplace_back(parameterPair(fn, fnParam, contextParam),
                              (fnField + "|" + contextField).str());
        break;
      }
      case kRelays: {
        const llvm::StringRef fn = in.str();
        const uint32_t fnParam = in.u32();
        const uint32_t contextParam = in.u32();
        const llvm::StringRef callee = in.str();
        const uint32_t fnArg = in.u32();
        const uint32_t contextArg = in.u32();
        if (in.ok())
          relays_.emplace_back(parameterPair(fn, fnParam, contextParam),
                               parameterPair(callee, fnArg, contextArg));
        break;
      }
      case kFieldCall: {
        const llvm::StringRef fnField = in.str();
        const llvm::StringRef contextField = in.str();
        const uint32_t position = in.u32();
        if (in.ok())
          fieldCalls_[(fnField + "|" + contextField).str()].insert(position);
        break;
      }
      case kLayout: {
        const llvm::StringRef key = in.str();
        LayoutFact layout;
        layout.raw = in.num() != 0;
        layout.first = in.str();
        const uint64_t n = in.num();
        for (uint64_t i = 0; i < n && in.ok(); ++i)
          layout.inside.push_back(in.str());
        if (!in.ok())
          return;
        layouts_.try_emplace(key, std::move(layout));
        break;
      }
      default:
        return;
      }
    }
  }

  // A parameter that is only handed on is what the callee casts it to, when
  // every callee that casts it agrees.
  void settleHandsOn() {
    bool changed = true;
    for (unsigned round = 0; changed && round < 32; ++round) {
      changed = false;
      for (const auto &[from, targets] : handsOn_) {
        for (const std::string &to : targets) {
          auto it = casts_.find(to);
          if (it == casts_.end())
            continue;
          const CastFact cast = it->second;
          auto [own, added] = casts_.try_emplace(from, cast);
          if (added) {
            changed = true;
          } else if (!own->second.unclear &&
                     (cast.unclear ||
                      own->second.type.key != cast.type.key)) {
            own->second.unclear = true;
            changed = true;
          }
        }
      }
    }
  }

  // Which parameter of the function a registrar is given receives the
  // context given beside it.
  void settleRegistrars() {
    for (const auto &[pair, fields] : keeps_)
      if (auto it = fieldCalls_.find(fields); it != fieldCalls_.end())
        positions_[pair].insert(it->second.begin(), it->second.end());
    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto &[pair, to] : relays_) {
        auto it = positions_.find(to);
        if (it == positions_.end())
          continue;
        const std::set<uint32_t> from = it->second;
        std::set<uint32_t> &own = positions_[pair];
        const size_t before = own.size();
        own.insert(from.begin(), from.end());
        changed = changed || own.size() != before;
      }
    }
  }

  const LayoutFact *layoutOf(llvm::StringRef key) const {
    auto it = layouts_.find(key);
    return it == layouts_.end() ? nullptr : &it->second;
  }

  // Whether an object of one type can be read as the other at the same
  // address. Unknown layouts are given the benefit of the doubt.
  bool compatible(llvm::StringRef a, llvm::StringRef b) const {
    if (a == b)
      return true;
    const auto levels = [](llvm::StringRef key) {
      return key.size() - key.ltrim('*').size();
    };
    if (levels(a) && levels(b)) {
      // Pointers to pointers: only the depth is certain to matter.
      return levels(a) == levels(b);
    }
    const LayoutFact *la = levels(a) ? nullptr : layoutOf(a);
    const LayoutFact *lb = levels(b) ? nullptr : layoutOf(b);
    if ((!la && !levels(a)) || (!lb && !levels(b)))
      return true;
    const auto holds = [](const LayoutFact *layout, llvm::StringRef key) {
      return layout && (layout->raw ||
                        std::find(layout->inside.begin(), layout->inside.end(),
                                  key) != layout->inside.end());
    };
    if (holds(la, b) || holds(lb, a))
      return true;
    // Types that start with the same member share a header.
    return la && lb && !la->first.empty() && la->first == lb->first;
  }

  // "(anonymous struct at x.c:3:1)" changes when the file does.
  static std::string withoutPlace(llvm::StringRef name) {
    const size_t at = name.find(" at ");
    const size_t end = name.rfind(')');
    if (at == llvm::StringRef::npos || end == llvm::StringRef::npos ||
        end < at)
      return name.str();
    return (name.take_front(at) + name.drop_front(end)).str();
  }

  bool judge(const GivenFact &given, llvm::StringRef fn, uint32_t param,
             std::vector<Diagnostic> &diagnostics) {
    auto it = casts_.find(parameter(fn, param));
    if (it == casts_.end() || it->second.unclear ||
        compatible(given.type.key, it->second.type.key))
      return false;
    const CastFact &cast = it->second;
    Diagnostic diag;
    diag.callLocation = given.site.str();
    const std::string from = "'" + given.type.name.str() + "'";
    const std::string to = "'" + cast.type.name.str() + "'";
    diag.message =
        "An object is read as an unrelated type through a void pointer: " +
        given.callerName.str() + " passes a " + from +
        (given.how == GivenFact::Direct
             ? " to "
             : " as the context of ") +
        cast.fnName.str() + ", which casts it to " + to + " at " +
        cast.site.str() + ". Neither type holds the other at its start.";
    diag.entities = {cast.fnName.str(), withoutPlace(given.type.name),
                     withoutPlace(cast.type.name)};
    diag.scope = given.scope.str();
    diagnostics.push_back(std::move(diag));
    return true;
  }

  llvm::StringMap<CastFact> casts_;
  std::map<std::string, std::set<std::string>> handsOn_;
  std::vector<GivenFact> given_;
  std::map<std::string, std::set<uint32_t>> positions_;
  std::vector<std::pair<std::string, std::string>> keeps_;
  std::vector<std::pair<std::string, std::string>> relays_;
  std::map<std::string, std::set<uint32_t>> fieldCalls_;
  llvm::StringMap<LayoutFact> layouts_;
};

} // namespace

void collectVoidContextFacts(clang::ASTContext &context, FactWriter &out) {
  Collector(context, out).run();
}

void analyzeVoidContexts(const FactCheckInput &input,
                         std::vector<Diagnostic> &diagnostics) {
  Analysis(input).run(diagnostics);
}

} // namespace vycor

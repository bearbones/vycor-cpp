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

#include "vycor/check/ErrorPointer.h"

#include "vycor/check/FactAst.h"
#include "vycor/check/FactCheck.h"
#include "vycor/check/GlobalIndex.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace vycor {
namespace {

// The two ways to report failure through a pointer.
enum Failure : uint32_t { kNone = 0, kNull = 1, kError = 2, kBoth = 3 };

// ---------------------------------------------------------------------------
// Records of one TU's facts. A <source> is a function, or a member that
// holds one: str key, num isField.
//
//   Returns   str fn, num failure, str fnName, str site, str scope
//   ReturnsOf str fn, <source>, num failures
//               the failures of the source that are returned as they are
//   Binds     str field, str fn, str fieldName
//   Uses      <source>, num tested, num reaching, str sourceName,
//             str scope, str callerName, str site, str useSite,
//             str callee, num param
//               a result tested for some failures is dereferenced; with a
//               callee, by the function it is passed to, or, for param
//               kMember, by whoever reads the member `callee` it is kept in
//   Reads     str fn, num param, num reaching, str site
//               the function dereferences its parameter; for param kMember,
//               a function dereferences the member `fn` of some object
//   Passes    str fn, num param, num reaching, str callee, num calleeParam
// ---------------------------------------------------------------------------

constexpr uint32_t kMember = ~0u;

enum RecordKind : uint32_t {
  kReturns = 1,
  kReturnsOf,
  kBinds,
  kUses,
  kReads,
  kPasses,
};

// Library functions that fail with (void *)-1.
constexpr const char *kFailsWithMinusOne[] = {
    "c:@F@mmap",
    "c:@F@mmap64",
    "c:@F@mremap",
    "c:@F@shmat",
    "c:@F@sbrk",
};

// Library functions that read or write through a parameter.
struct KnownRead {
  const char *key;
  uint32_t param;
};
constexpr KnownRead kKnownReads[] = {
    {"c:@F@memcpy", 0},  {"c:@F@memcpy", 1}, {"c:@F@memmove", 0},
    {"c:@F@memmove", 1}, {"c:@F@memset", 0}, {"c:@F@memcmp", 0},
    {"c:@F@memcmp", 1},  {"c:@F@strlen", 0}, {"c:@F@strcpy", 0},
    {"c:@F@strcpy", 1},  {"c:@F@strcmp", 0}, {"c:@F@strcmp", 1},
};

// ---------------------------------------------------------------------------
// Collection
// ---------------------------------------------------------------------------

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
    forEachInitializer(context_,
                       [&](const clang::NamedDecl *, const clang::Expr *init) {
                         forEachStmt(init, [&](const clang::Stmt *stmt) {
                           if (const auto *list =
                                   llvm::dyn_cast<clang::InitListExpr>(stmt))
                             bindings(list);
                         });
                       });
  }

private:
  // What a variable or member holds.
  struct Value {
    enum Kind { Unknown, Null, Error, Call, Param, Member } kind = Unknown;
    std::string source; // Call: the function's or member's key; Member
    bool isField = false;
    std::string sourceName;
    uint32_t param = 0;
    clang::SourceLocation at;
    uint32_t tested = 0; // Failure bits
  };

  // A condition the code being read depends on.
  struct Condition {
    const clang::Expr *expr;
    bool holds; // the branch taken when it is true
  };

  void function(const clang::FunctionDecl *fn) {
    fn_ = fn;
    values_.assign(1, Value()); // 0: unknown
    places_.clear();
    conditions_.clear();
    fields_.clear();
    for (const clang::ParmVarDecl *param : fn->parameters()) {
      if (!param->getType()->isPointerType())
        continue;
      Value value;
      value.kind = Value::Param;
      value.param = param->getFunctionScopeIndex();
      places_[placeOf(param)] = add(value);
    }
    walk(fn->getBody());
    kept();
  }

  // Results that members still hold when the function ends.
  void kept() {
    for (const auto &[place, field] : fields_) {
      auto it = places_.find(place);
      if (it == places_.end())
        continue;
      const Value &value = values_[it->second];
      if (value.kind == Value::Call && value.tested != 0 &&
          value.tested != kBoth)
        use(value, value.at, names_.key(field), kMember);
    }
  }

  uint32_t add(Value value) {
    values_.push_back(std::move(value));
    return static_cast<uint32_t>(values_.size() - 1);
  }

  // ---- places ---------------------------------------------------------

  static std::string placeOf(const clang::ValueDecl *decl) {
    return std::to_string(
        reinterpret_cast<uintptr_t>(decl->getCanonicalDecl()));
  }

  // The variable, or member of one, an expression names; "" for others.
  static std::string placeOf(const clang::Expr *expr) {
    expr = stripCasts(expr);
    if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr))
      return llvm::isa<clang::VarDecl>(ref->getDecl())
                 ? placeOf(ref->getDecl())
                 : std::string();
    if (llvm::isa<clang::CXXThisExpr>(expr))
      return "this";
    if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(expr)) {
      const std::string base = placeOf(member->getBase());
      return base.empty() ? base
                          : base + "." + placeOf(member->getMemberDecl());
    }
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(expr);
        op && op->getOpcode() == clang::BO_Assign)
      return placeOf(op->getLHS());
    return {};
  }

  // The value an expression has, as an index into values_.
  uint32_t valueOf(const clang::Expr *expr) {
    expr = stripCasts(expr);
    if (!expr || expr->isValueDependent())
      return 0;
    if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(expr)) {
      const clang::CompoundStmt *body = block->getSubStmt();
      const auto *last = body && !body->body_empty()
                             ? llvm::dyn_cast<clang::Expr>(body->body_back())
                             : nullptr;
      return last ? valueOf(last) : 0;
    }
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(expr);
        op && op->getOpcode() == clang::BO_Comma)
      return valueOf(op->getRHS());
    if (const std::string place = placeOf(expr); !place.empty()) {
      auto it = places_.find(place);
      return it == places_.end() ? 0 : it->second;
    }
    Value value;
    value.at = expr->getBeginLoc();
    if (expr->isNullPointerConstant(
            context_, clang::Expr::NPC_ValueDependentIsNotNull)) {
      value.kind = Value::Null;
      return add(value);
    }
    if (isMinusOne(expr)) {
      value.kind = Value::Error;
      return add(value);
    }
    const auto *call = llvm::dyn_cast<clang::CallExpr>(expr);
    if (!call)
      return 0;
    if (const clang::FunctionDecl *callee = calleeOf(call)) {
      if (isDispatched(call))
        return 0;
      if (isErrorCast(callee))
        return 0; // the error of another pointer: see returned()
      if (isMadeError(callee)) {
        value.kind = Value::Error;
        return add(value);
      }
      value.source = names_.key(callee).str();
      value.sourceName = callee->getQualifiedNameAsString();
    } else if (const clang::FieldDecl *field = calledField(call)) {
      value.source = names_.key(field).str();
      value.sourceName = field->getQualifiedNameAsString();
      value.isField = true;
    }
    if (value.source.empty())
      return 0;
    value.kind = Value::Call;
    return add(value);
  }

  const clang::FieldDecl *calledField(const clang::CallExpr *call) const {
    const clang::Expr *callee = stripCasts(call->getCallee());
    while (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(callee)) {
      if (op->getOpcode() != clang::UO_Deref)
        return nullptr;
      callee = stripCasts(op->getSubExpr());
    }
    const auto *member = llvm::dyn_cast<clang::MemberExpr>(callee);
    return member ? llvm::dyn_cast<clang::FieldDecl>(member->getMemberDecl())
                  : nullptr;
  }

  // (void *)-1 with its casts removed.
  bool isMinusOne(const clang::Expr *expr) const {
    if (!expr->getType()->isIntegerType())
      return false;
    const auto value = expr->getIntegerConstantExpr(context_);
    return value && value->isSigned() && value->isAllOnes();
  }

  static llvm::StringRef nameOf(const clang::FunctionDecl *fn) {
    return fn->getIdentifier() ? fn->getName() : llvm::StringRef();
  }
  static bool isMadeError(const clang::FunctionDecl *fn) {
    return nameOf(fn) == "ERR_PTR";
  }
  static bool isErrorCast(const clang::FunctionDecl *fn) {
    return nameOf(fn) == "ERR_CAST";
  }

  // ---- reading in the order of execution ------------------------------

  void walk(const clang::Stmt *stmt) {
    if (!stmt)
      return;
    if (llvm::isa<clang::LambdaExpr, clang::UnaryExprOrTypeTraitExpr,
                  clang::CXXTypeidExpr, clang::CXXNoexceptExpr>(stmt))
      return;
    if (const auto *test = llvm::dyn_cast<clang::IfStmt>(stmt)) {
      walk(test->getInit());
      if (test->getConditionVariableDeclStmt())
        walk(test->getConditionVariableDeclStmt());
      condition(test->getCond());
      branches(test->getCond(), test->getThen(), test->getElse());
      return;
    }
    if (const auto *pick = llvm::dyn_cast<clang::ConditionalOperator>(stmt)) {
      condition(pick->getCond());
      branches(pick->getCond(), pick->getTrueExpr(), pick->getFalseExpr());
      return;
    }
    if (const auto *loop = llvm::dyn_cast<clang::WhileStmt>(stmt)) {
      condition(loop->getCond());
      branches(loop->getCond(), loop->getBody(), nullptr);
      return;
    }
    if (const auto *loop = llvm::dyn_cast<clang::ForStmt>(stmt)) {
      walk(loop->getInit());
      if (loop->getCond())
        condition(loop->getCond());
      branches(loop->getCond(), loop->getBody(), nullptr);
      walk(loop->getInc());
      return;
    }
    if (const auto *loop = llvm::dyn_cast<clang::DoStmt>(stmt)) {
      walk(loop->getBody());
      condition(loop->getCond());
      return;
    }
    if (const auto *cases = llvm::dyn_cast<clang::SwitchStmt>(stmt)) {
      walk(cases->getInit());
      walk(cases->getCond());
      branch(cases->getCond(), true, cases->getBody());
      return;
    }
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      binary(op);
      return;
    }
    if (const auto *result = llvm::dyn_cast<clang::ReturnStmt>(stmt)) {
      walk(result->getRetValue());
      if (result->getRetValue() && fn_->getReturnType()->isPointerType())
        returned(result->getRetValue(), result->getBeginLoc());
      return;
    }
    if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt)) {
      for (const clang::Decl *decl : decls->decls())
        if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl);
            var && var->hasInit()) {
          walk(var->getInit());
          if (var->getType()->isPointerType())
            places_[placeOf(var)] = valueOf(var->getInit());
        }
      return;
    }
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt);
        op && op->getOpcode() == clang::UO_AddrOf) {
      // &p->member computes an address and reads nothing.
      const auto *member = llvm::dyn_cast<clang::MemberExpr>(
          op->getSubExpr()->IgnoreParens());
      walk(member ? member->getBase() : op->getSubExpr());
      forget(op->getSubExpr());
      return;
    }
    for (const clang::Stmt *child : stmt->children())
      walk(child);
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      if (op->getOpcode() == clang::UO_LNot)
        testedNull(op->getSubExpr());
      else if (op->getOpcode() == clang::UO_Deref)
        dereferenced(op->getSubExpr(), op->getBeginLoc());
      else if (op->isIncrementDecrementOp())
        forget(op->getSubExpr());
    } else if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(stmt)) {
      if (member->isArrow())
        dereferenced(member->getBase(), member->getMemberLoc());
    } else if (const auto *index =
                   llvm::dyn_cast<clang::ArraySubscriptExpr>(stmt)) {
      dereferenced(index->getBase(), index->getBeginLoc());
    } else if (const auto *cast = llvm::dyn_cast<clang::CastExpr>(stmt)) {
      // Whatever is done with the number may be a test.
      if (cast->getCastKind() == clang::CK_PointerToIntegral)
        tested(cast->getSubExpr(), kBoth);
      else if (cast->getCastKind() == clang::CK_PointerToBoolean)
        tested(cast->getSubExpr(), kNull);
    } else if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(stmt)) {
      bindings(list);
    } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
      called(call);
    }
  }

  void condition(const clang::Expr *cond) {
    if (!cond)
      return;
    ++inCondition_;
    walk(cond);
    --inCondition_;
    testedNull(cond);
  }

  void branch(const clang::Expr *cond, bool holds, const clang::Stmt *body) {
    if (!body)
      return;
    conditions_.push_back({cond, holds});
    walk(body);
    conditions_.pop_back();
  }

  // Two ways through the code. One that leaves says nothing about what
  // follows; where the two disagree on a value, it is unknown.
  void branches(const clang::Expr *cond, const clang::Stmt *whenTrue,
                const clang::Stmt *whenFalse) {
    const std::map<std::string, uint32_t> before = places_;
    branch(cond, true, whenTrue);
    std::map<std::string, uint32_t> after = std::move(places_);
    places_ = before;
    branch(cond, false, whenFalse);
    if (leaves(whenTrue))
      return;
    if (leaves(whenFalse)) {
      places_ = std::move(after);
      return;
    }
    // A member first read in one branch still holds what it held before.
    const auto isMember = [&](uint32_t value) {
      return values_[value].kind == Value::Member;
    };
    for (auto &[place, value] : places_) {
      auto it = after.find(place);
      if (it == after.end() ? !isMember(value) : it->second != value)
        value = 0;
    }
    for (const auto &[place, value] : after)
      places_.try_emplace(place, isMember(value) ? value : 0);
  }

  static bool leaves(const clang::Stmt *stmt) {
    while (stmt) {
      if (const auto *body = llvm::dyn_cast<clang::CompoundStmt>(stmt))
        stmt = body->body_empty() ? nullptr : body->body_back();
      else if (const auto *label = llvm::dyn_cast<clang::LabelStmt>(stmt))
        stmt = label->getSubStmt();
      else
        break;
    }
    if (const auto *expr = llvm::dyn_cast_or_null<clang::Expr>(stmt))
      stmt = stripCasts(expr);
    return stmt && isExit(stmt);
  }

  void binary(const clang::BinaryOperator *op) {
    if (op->isLogicalOp()) {
      walk(op->getLHS());
      testedNull(op->getLHS());
      conditions_.push_back(
          {op->getLHS(), op->getOpcode() == clang::BO_LAnd});
      walk(op->getRHS());
      testedNull(op->getRHS());
      conditions_.pop_back();
      return;
    }
    walk(op->getRHS());
    walk(op->getLHS());
    if (op->isAssignmentOp()) {
      if (const std::string place = placeOf(op->getLHS()); !place.empty()) {
        // What was known of its members was about the old object.
        for (auto it = places_.lower_bound(place + ".");
             it != places_.end() && llvm::StringRef(it->first)
                                        .starts_with(place + ".");)
          it = places_.erase(it);
        places_[place] = op->getOpcode() == clang::BO_Assign &&
                                 op->getType()->isPointerType()
                             ? valueOf(op->getRHS())
                             : 0;
      }
      if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(
              op->getLHS()->IgnoreParens()))
        if (const auto *field =
                llvm::dyn_cast<clang::FieldDecl>(member->getMemberDecl()))
          fields_.try_emplace(placeOf(op->getLHS()), field);
      if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(
              op->getLHS()->IgnoreParens()))
        binding(member->getMemberDecl(), op->getRHS());
      return;
    }
    if (!op->isComparisonOp())
      return;
    const auto compared = [&](const clang::Expr *pointer,
                              const clang::Expr *with) {
      with = stripCasts(with);
      if (with->isValueDependent())
        return;
      if (with->isNullPointerConstant(
              context_, clang::Expr::NPC_ValueDependentIsNotNull))
        tested(pointer, kNull);
      else if (isMinusOne(with))
        tested(pointer, kError);
      else
        tested(pointer, kBoth); // equal to a pointer that is good
    };
    compared(op->getLHS(), op->getRHS());
    compared(op->getRHS(), op->getLHS());
  }

  // The pointer p in &p->member: who reads the member reads through p.
  static const clang::Expr *objectIn(const clang::Expr *arg) {
    const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stripCasts(arg));
    if (!op || op->getOpcode() != clang::UO_AddrOf)
      return arg;
    const clang::Expr *at = op->getSubExpr()->IgnoreParens();
    while (const auto *member = llvm::dyn_cast<clang::MemberExpr>(at)) {
      if (member->isArrow())
        return member->getBase();
      at = member->getBase()->IgnoreParens();
    }
    return arg;
  }

  void called(const clang::CallExpr *call) {
    const clang::FunctionDecl *callee = calleeOf(call);
    if (!callee) {
      if (inCondition_)
        for (const clang::Expr *arg : call->arguments())
          tested(arg, kBoth);
      return;
    }
    const llvm::StringRef name = nameOf(callee);
    if (isOneOf(name, {"IS_ERR", "PTR_ERR", "PTR_ERR_OR_ZERO",
                       "IS_ERR_OR_NULL"})) {
      if (call->getNumArgs() == 1)
        tested(call->getArg(0), name == "IS_ERR_OR_NULL" ? kBoth : kError);
      return;
    }
    if (isMadeError(callee) || isErrorCast(callee))
      return;
    if (isDispatched(call))
      return;
    const llvm::ArrayRef<const clang::Expr *> args = argumentsOf(call, callee);
    const size_t count = std::min<size_t>(args.size(), callee->getNumParams());
    for (size_t i = 0; i < count; ++i) {
      if (!callee->getParamDecl(i)->getType()->isPointerType())
        continue;
      used(objectIn(args[i]), args[i]->getBeginLoc(), names_.key(callee),
           static_cast<uint32_t>(i));
      // A function whose answer decides may be a test of its own.
      if (inCondition_)
        tested(args[i], kBoth);
    }
  }

  // ---- events ---------------------------------------------------------

  Value *held(const clang::Expr *expr) {
    const std::string place = placeOf(expr);
    if (place.empty())
      return nullptr;
    auto it = places_.find(place);
    if (it == places_.end()) {
      // A member's value from before this function.
      const auto *member = llvm::dyn_cast<clang::MemberExpr>(stripCasts(expr));
      const auto *field =
          member ? llvm::dyn_cast<clang::FieldDecl>(member->getMemberDecl())
                 : nullptr;
      if (!field || !field->getType()->isPointerType())
        return nullptr;
      Value value;
      value.kind = Value::Member;
      value.source = names_.key(field).str();
      it = places_.emplace(place, add(std::move(value))).first;
    }
    return it->second == 0 ? nullptr : &values_[it->second];
  }

  void tested(const clang::Expr *expr, uint32_t failures) {
    if (Value *value = held(expr))
      value->tested |= failures;
  }

  void testedNull(const clang::Expr *expr) {
    if (expr->getType()->isPointerType() ||
        stripCasts(expr)->getType()->isPointerType())
      tested(expr, kNull);
  }

  void forget(const clang::Expr *expr) {
    if (const std::string place = placeOf(expr); !place.empty())
      places_[place] = 0;
  }

  void dereferenced(const clang::Expr *expr, clang::SourceLocation at) {
    used(expr, at, {}, 0);
  }

  // Whether every condition around the code is about this expression.
  bool onlyItsOwnConditions(const clang::Expr *expr) const {
    const std::string place = placeOf(expr);
    for (const Condition &around : conditions_) {
      bool own = false;
      if (around.expr)
        forEachStmt(around.expr, [&](const clang::Stmt *inner) {
          if (const auto *part = llvm::dyn_cast<clang::DeclRefExpr>(inner))
            own = own || placeOf(part) == place;
        });
      if (!own)
        return false;
    }
    return true;
  }

  // The value is dereferenced here, or handed to a callee that may do so.
  void used(const clang::Expr *expr, clang::SourceLocation at,
            llvm::StringRef callee, uint32_t calleeParam) {
    Value *value = held(expr);
    if (!value || value->tested == kBoth)
      return;
    const uint32_t reaching = kBoth & ~value->tested;
    if (value->kind == Value::Param || value->kind == Value::Member) {
      if (!onlyItsOwnConditions(expr))
        return;
      const bool member = value->kind == Value::Member;
      if (member && !memberReads_
                         .insert(value->source + "|" +
                                 std::to_string(reaching) + "|" +
                                 callee.str() + "|" +
                                 std::to_string(calleeParam))
                         .second)
        return;
      out_.num(callee.empty() ? kReads : kPasses);
      out_.str(member ? llvm::StringRef(value->source) : names_.key(fn_));
      out_.num(member ? kMember : value->param);
      out_.num(reaching);
      if (callee.empty()) {
        out_.str(names_.at(at));
      } else {
        out_.str(callee);
        out_.num(calleeParam);
      }
      return;
    }
    if (value->kind == Value::Call && value->tested != 0)
      use(*value, at, callee, calleeParam);
  }

  void use(const Value &value, clang::SourceLocation at,
           llvm::StringRef callee, uint32_t calleeParam) {
    out_.num(kUses);
    out_.str(value.source);
    out_.num(value.isField);
    out_.num(value.tested);
    out_.num(kBoth & ~value.tested);
    out_.str(value.sourceName);
    out_.str(reportScope(fn_));
    out_.str(fn_->getQualifiedNameAsString());
    out_.str(names_.at(value.at));
    out_.str(names_.at(at));
    out_.str(callee);
    out_.num(calleeParam);
  }

  // Which failures a value is known to be, from the conditions around.
  uint32_t knownFailure(const clang::Expr *expr) const {
    const std::string place = placeOf(expr);
    if (place.empty())
      return 0;
    uint32_t known = 0;
    for (const Condition &around : conditions_)
      if (around.expr)
        known |= failureWhen(around.expr, around.holds, place);
    return known;
  }

  uint32_t failureWhen(const clang::Expr *cond, bool holds,
                       llvm::StringRef place) const {
    cond = stripCasts(cond);
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(cond);
        op && op->getOpcode() == clang::UO_LNot) {
      if (placeOf(op->getSubExpr()) == place)
        return holds ? kNull : kNone;
      return failureWhen(op->getSubExpr(), !holds, place);
    }
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(cond)) {
      if (op->isLogicalOp())
        return failureWhen(op->getLHS(), holds, place) |
               failureWhen(op->getRHS(), holds, place);
      if (op->isEqualityOp()) {
        const bool left = placeOf(op->getLHS()) == place;
        if ((!left && placeOf(op->getRHS()) != place) ||
            holds != (op->getOpcode() == clang::BO_EQ))
          return 0;
        const clang::Expr *with =
            stripCasts(left ? op->getRHS() : op->getLHS());
        return isMinusOne(with) ? kError
               : with->isNullPointerConstant(
                     context_, clang::Expr::NPC_ValueDependentIsNotNull)
                   ? kNull
                   : kNone;
      }
      return 0;
    }
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(cond)) {
      const clang::FunctionDecl *callee = calleeOf(call);
      if (!callee || call->getNumArgs() == 0)
        return 0;
      if (nameOf(callee) == "__builtin_expect")
        return failureWhen(call->getArg(0), holds, place);
      if (!holds || placeOf(call->getArg(0)) != place)
        return 0;
      return nameOf(callee) == "IS_ERR"           ? kError
             : nameOf(callee) == "IS_ERR_OR_NULL" ? kBoth
                                                  : kNone;
    }
    return 0;
  }

  // ---- what a function returns ----------------------------------------

  void returned(const clang::Expr *expr, clang::SourceLocation at) {
    expr = stripCasts(expr);
    if (const auto *pick = llvm::dyn_cast<clang::ConditionalOperator>(expr)) {
      conditions_.push_back({pick->getCond(), true});
      returned(pick->getTrueExpr(), at);
      conditions_.back().holds = false;
      returned(pick->getFalseExpr(), at);
      conditions_.pop_back();
      return;
    }
    if (const auto *pick =
            llvm::dyn_cast<clang::BinaryConditionalOperator>(expr)) {
      returnedValue(valueOf(pick->getCommon()), kError, at);
      returned(pick->getFalseExpr(), at);
      return;
    }
    if (const auto *call = llvm::dyn_cast<clang::CallExpr>(expr))
      if (const clang::FunctionDecl *callee = calleeOf(call);
          callee && isErrorCast(callee) && call->getNumArgs() == 1) {
        returnedValue(valueOf(call->getArg(0)), kError, at);
        return;
      }
    const uint32_t value = valueOf(expr);
    const uint32_t known = knownFailure(expr);
    returnedValue(value, known ? known : kBoth & ~values_[value].tested, at);
  }

  void returnedValue(uint32_t index, uint32_t failures,
                     clang::SourceLocation at) {
    const Value &value = values_[index];
    if (value.kind == Value::Null || value.kind == Value::Error) {
      const uint32_t failure = value.kind == Value::Null ? kNull : kError;
      if (!(failures & failure) || isStub())
        return;
      out_.num(kReturns);
      out_.str(names_.key(fn_));
      out_.num(failure);
      out_.str(fn_->getQualifiedNameAsString());
      out_.str(names_.at(at));
      out_.str(reportScope(fn_));
    } else if (value.kind == Value::Call && failures != 0) {
      out_.num(kReturnsOf);
      out_.str(names_.key(fn_));
      out_.str(value.source);
      out_.num(value.isField);
      out_.num(failures);
    }
  }

  // { return NULL; } in a header: what a feature that is compiled out
  // leaves behind. Callers are written for the real function.
  bool isStub() const {
    const clang::SourceManager &sm = context_.getSourceManager();
    const auto *body = llvm::dyn_cast<clang::CompoundStmt>(fn_->getBody());
    return body && body->size() == 1 &&
           !sm.isWrittenInMainFile(sm.getExpansionLoc(fn_->getLocation()));
  }

  // ---- members that hold functions ------------------------------------

  void binding(const clang::ValueDecl *member, const clang::Expr *value) {
    const auto *field = llvm::dyn_cast_or_null<clang::FieldDecl>(member);
    if (!field || !field->getType()->isFunctionPointerType() || !value)
      return;
    const clang::FunctionType *type =
        field->getType()->getPointeeType()->getAs<clang::FunctionType>();
    if (!type || !type->getReturnType()->isPointerType())
      return;
    value = stripCasts(value);
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(value);
        op && op->getOpcode() == clang::UO_AddrOf)
      value = stripCasts(op->getSubExpr());
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(value);
    const auto *fn =
        ref ? llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl()) : nullptr;
    if (!fn)
      return;
    out_.num(kBinds);
    out_.str(names_.key(field));
    out_.str(names_.key(fn));
    out_.str(field->getName());
  }

  void bindings(const clang::InitListExpr *list) {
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
      binding(field, list->getInit(at++));
    }
  }

  clang::ASTContext &context_;
  FactNames names_;
  FactWriter &out_;
  const clang::FunctionDecl *fn_ = nullptr;
  std::vector<Value> values_;
  // Ordered: an assignment drops the members of what it replaces.
  std::map<std::string, uint32_t> places_;
  std::vector<Condition> conditions_;
  unsigned inCondition_ = 0;
  // The members results were stored to.
  std::map<std::string, const clang::FieldDecl *> fields_;
  llvm::StringSet<> visited_;
  llvm::StringSet<> memberReads_;
};

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

struct Witness {
  llvm::StringRef fnName;
  llvm::StringRef site;
  llvm::StringRef scope;
  llvm::StringRef through; // the member it was called through last
};

struct Contract {
  std::optional<Witness> null, error;
  std::optional<Witness> &of(uint32_t failure) {
    return failure == kNull ? null : error;
  }
};

struct Use {
  llvm::StringRef source;
  uint32_t tested = 0;
  uint32_t reaching = 0;
  llvm::StringRef sourceName, scope, callerName, site, useSite, callee;
  uint32_t param = 0;
};

struct Edge {
  llvm::StringRef from; // the function returned from, or that binds
  std::string to;       // gains its failures
  llvm::StringRef through; // the member, when one binds the function
  uint32_t failures;
};

struct PassEdge {
  std::string from, to; // fn#param handed to callee#param
  uint32_t failures;
};

class Analysis {
public:
  explicit Analysis(const FactCheckInput &input) {
    for (const char *key : kFailsWithMinusOne)
      contracts_[key].error = Witness{llvm::StringRef(key).substr(5), "", "", ""};
    for (const KnownRead &known : kKnownReads)
      reads_[parameter(known.key, known.param)] = {kBoth, ""};
    for (const CheckFacts *facts : input.tus)
      read(facts->bytes);
  }

  void run(std::vector<Diagnostic> &diagnostics) {
    settle();
    llvm::StringSet<> seen; // one finding for a result
    for (const Use &use : uses_)
      judge(use, seen, diagnostics);
    for (const auto &[at, callers] : throughMembers_)
      judgeMember(at.first, at.second, callers, diagnostics);
  }

private:
  struct ReadFact {
    uint32_t failures = 0;
    llvm::StringRef site;
  };

  static std::string parameter(llvm::StringRef fn, uint32_t index) {
    return (fn + "#" + llvm::Twine(index)).str();
  }

  void read(llvm::StringRef bytes) {
    FactReader in(bytes);
    while (in.more()) {
      switch (in.u32()) {
      case kReturns: {
        const llvm::StringRef fn = in.str();
        const uint32_t failure = in.u32();
        Witness witness;
        witness.fnName = in.str();
        witness.site = in.str();
        witness.scope = in.str();
        if (!in.ok())
          return;
        auto &held = contracts_[fn].of(failure);
        if (!held)
          held = witness;
        break;
      }
      case kReturnsOf: {
        const llvm::StringRef fn = in.str();
        const llvm::StringRef source = in.str();
        in.num();
        const uint32_t failures = in.u32();
        if (!in.ok())
          return;
        edges_.push_back({source, fn.str(), "", failures});
        break;
      }
      case kBinds: {
        const llvm::StringRef field = in.str();
        const llvm::StringRef fn = in.str();
        const llvm::StringRef name = in.str();
        if (!in.ok())
          return;
        edges_.push_back({fn, field.str(), field, kBoth});
        fieldNames_.try_emplace(field, name);
        break;
      }
      case kUses: {
        Use use;
        use.source = in.str();
        in.num();
        use.tested = in.u32();
        use.reaching = in.u32();
        use.sourceName = in.str();
        use.scope = in.str();
        use.callerName = in.str();
        use.site = in.str();
        use.useSite = in.str();
        use.callee = in.str();
        use.param = in.u32();
        if (!in.ok())
          return;
        uses_.push_back(use);
        break;
      }
      case kReads: {
        const llvm::StringRef fn = in.str();
        const uint32_t param = in.u32();
        const uint32_t failures = in.u32();
        const llvm::StringRef site = in.str();
        if (!in.ok())
          return;
        ReadFact &fact = reads_[parameter(fn, param)];
        if (fact.failures == 0)
          fact.site = site;
        fact.failures |= failures;
        break;
      }
      case kPasses: {
        const llvm::StringRef fn = in.str();
        const uint32_t param = in.u32();
        const uint32_t failures = in.u32();
        const llvm::StringRef callee = in.str();
        const uint32_t to = in.u32();
        if (!in.ok())
          return;
        passes_.push_back(
            {parameter(fn, param), parameter(callee, to), failures});
        break;
      }
      default:
        return;
      }
    }
  }

  void settle() {
    // Each round carries facts one call further; both sets only grow.
    bool changed = true;
    while (changed) {
      changed = false;
      for (const Edge &edge : edges_) {
        auto it = contracts_.find(edge.from);
        if (it == contracts_.end())
          continue;
        Contract from = it->second;
        for (uint32_t failure : {kNull, kError}) {
          if (!(edge.failures & failure) || !from.of(failure))
            continue;
          auto &held = contracts_[edge.to].of(failure);
          if (!held) {
            held = from.of(failure);
            if (!edge.through.empty())
              held->through = edge.through;
            changed = true;
          }
        }
      }
    }
    changed = true;
    while (changed) {
      changed = false;
      for (const PassEdge &pass : passes_) {
        auto it = reads_.find(pass.to);
        if (it == reads_.end())
          continue;
        const ReadFact to = it->second;
        ReadFact &own = reads_[pass.from];
        const uint32_t gained = to.failures & pass.failures & ~own.failures;
        if (!gained)
          continue;
        if (own.failures == 0)
          own.site = to.site;
        own.failures |= gained;
        changed = true;
      }
    }
  }

  struct Caller {
    const Use *use;
    Witness witness;
    llvm::StringRef readAt;
  };

  static void report(const Caller &caller, uint32_t failure,
                     std::vector<Diagnostic> &diagnostics) {
    const Use &use = *caller.use;
    const Witness &witness = caller.witness;
    Diagnostic diag;
    diag.callLocation = use.site.str();
    diag.message =
        "A failure is not recognized: " + use.callerName.str() +
        " tests the result of " + use.sourceName.str() + " only for " +
        other(failure) + ", but it can be " + pointer(failure) + " (" +
        witness.fnName.str() +
        (witness.site.empty() ? std::string() : ", " + witness.site.str()) +
        "), which is then dereferenced at " + caller.readAt.str() + ".";
    diag.entities = {use.sourceName.str(), witness.fnName.str(),
                     failure == kNull ? "null" : "error"};
    diag.scope = use.scope.str();
    diagnostics.push_back(std::move(diag));
  }

  static std::string pointer(uint32_t failure) {
    return failure == kNull ? "a null pointer" : "an error pointer";
  }
  static std::string other(uint32_t failure) {
    return pointer(failure == kNull ? kError : kNull);
  }

  // Callers that reach functions through a member do not know which one they
  // get, so either side can be the one that is wrong. The side with fewer
  // functions is reported.
  void judgeMember(llvm::StringRef field, uint32_t failure,
                   const std::vector<Caller> &callers,
                   std::vector<Diagnostic> &diagnostics) {
    std::map<llvm::StringRef, Witness> failing; // by where they return it
    bool placed = true;
    for (const Edge &edge : edges_) {
      if (edge.through != field)
        continue;
      auto it = contracts_.find(edge.from);
      if (it == contracts_.end() || !it->second.of(failure))
        continue;
      const Witness &witness = *it->second.of(failure);
      placed = placed && !witness.site.empty();
      failing.emplace(witness.site, witness);
    }
    if (!placed || failing.size() > callers.size()) {
      for (const Caller &caller : callers)
        report(caller, failure, diagnostics);
      return;
    }
    const Caller &first = *std::min_element(
        callers.begin(), callers.end(), [](const Caller &a, const Caller &b) {
          return a.use->site < b.use->site;
        });
    const std::string name = fieldNames_.lookup(field).str();
    for (const auto &[site, witness] : failing) {
      Diagnostic diag;
      diag.callLocation = site.str();
      diag.message = "A failure is not recognized: " + witness.fnName.str() +
                     " returns " + pointer(failure) + ", but " +
                     first.use->callerName.str() + ", which calls it through '" +
                     name + "', tests the result only for " + other(failure) +
                     " at " + first.use->site.str() +
                     " and then dereferences it at " + first.readAt.str();
      if (callers.size() > 1)
        diag.message += ". " + std::to_string(callers.size()) +
                        " calls through that member do so";
      diag.message += ".";
      diag.entities = {name, witness.fnName.str(),
                       failure == kNull ? "null" : "error"};
      diag.scope = witness.scope.str();
      diagnostics.push_back(std::move(diag));
    }
  }

  void judge(const Use &use, llvm::StringSet<> &seen,
             std::vector<Diagnostic> &diagnostics) {
    uint32_t reaching = use.reaching;
    llvm::StringRef site = use.useSite;
    if (!use.callee.empty()) {
      auto it = reads_.find(parameter(use.callee, use.param));
      if (it == reads_.end())
        return;
      reaching &= it->second.failures;
      if (!it->second.site.empty())
        site = it->second.site;
    }
    auto it = contracts_.find(use.source);
    if (it == contracts_.end())
      return;
    for (uint32_t failure : {kNull, kError}) {
      const auto &witness = it->second.of(failure);
      if (!(reaching & failure) || !witness ||
          !seen.insert((use.callerName + "|" + use.site).str()).second)
        continue;
      const Caller caller{&use, *witness, site};
      if (witness->through.empty())
        report(caller, failure, diagnostics);
      else
        throughMembers_[{witness->through, failure}].push_back(caller);
    }
  }

  llvm::StringMap<Contract> contracts_;
  std::vector<Edge> edges_;
  llvm::StringMap<ReadFact> reads_;
  std::vector<PassEdge> passes_;
  std::vector<Use> uses_;
  llvm::StringMap<llvm::StringRef> fieldNames_;
  // The callers that miss a failure which reached them through a member.
  std::map<std::pair<llvm::StringRef, uint32_t>, std::vector<Caller>>
      throughMembers_;
};

} // namespace

void collectErrorPointerFacts(clang::ASTContext &context, FactWriter &out) {
  Collector(context, out).run();
}

void analyzeErrorPointers(const FactCheckInput &input,
                          std::vector<Diagnostic> &diagnostics) {
  Analysis(input).run(diagnostics);
}

} // namespace vycor

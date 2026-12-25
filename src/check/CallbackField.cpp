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

#include "vycor/check/CallbackField.h"

#include "vycor/check/FactAst.h"
#include "vycor/check/GlobalIndex.h"

#include "clang/AST/ExprCXX.h"
#include "clang/Lex/Lexer.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <tuple>

namespace vycor {

namespace {

// ---------------------------------------------------------------------------
// The facts.
//
//   Object   str fn, str fnName, num origin, <origin>, num whole,
//            num n, n * str member, num m, m * (str callee, num param)
//              one object the function holds a pointer to, the members it
//              sets, and where it hands the pointer. origin is kParam
//              (num index), kFresh (str allocator, str record, str recordName,
//              str site, str scope: allocated here and returned), or kResult (str
//              callee: what a call returned). whole: cleared, copied over, or
//              given to code nobody can see, so any member may be set. The
//              object of a method is its parameter kThis
//   Record   str record, num n, n * (str member, str memberName)
//              the function-pointer members without an initializer
//   Read     str member, num call, str fnName, str site
//   Returns  str fn, str allocator, num only
//              a function whose result is another function's ("": not one's),
//              and whether that is all it does with it
//   Kept     num n, n * str member, num m, m * (str record, str callee,
//            num param)
//              what is done to objects reached through no local pointer; with
//              no callee, any member of one may be set
// ---------------------------------------------------------------------------

enum RecordKind : uint32_t { kObject = 1, kRecord, kRead, kReturns, kKept };
enum OriginKind : uint32_t { kParam = 0, kFresh = 1, kResult = 2 };

const char *const kUncleared = "malloc";
constexpr uint32_t kThis = ~0u;

llvm::StringRef plainName(const clang::FunctionDecl *fn) {
  const clang::IdentifierInfo *id = fn ? fn->getIdentifier() : nullptr;
  if (!id)
    return {};
  const clang::DeclContext *in = fn->getDeclContext()->getRedeclContext();
  return in->isTranslationUnit() || in->isStdNamespace()
             ? id->getName()
             : llvm::StringRef();
}

bool leavesMemoryUncleared(llvm::StringRef name) {
  name.consume_back("_noprof"); // what the kernel's macros of the name call
  return isOneOf(name, {"malloc", "aligned_alloc", "memalign", "kmalloc",
                        "kmalloc_node", "vmalloc", "kvmalloc"});
}

class Collector {
public:
  Collector(clang::ASTContext &context, FactWriter &out)
      : context_(context), names_(context), out_(out) {}

  void run() {
    forEachFunctionBody(context_, [&](const clang::FunctionDecl *fn) {
      const llvm::StringRef key = names_.key(fn);
      if (!key.empty() && functions_.insert(key).second)
        function(fn);
    });
    forEachInitializer(context_, [&](const clang::NamedDecl *at,
                                     const clang::Expr *init) {
      start(at);
      scan(init);
      finish();
    });
  }

private:
  struct Object {
    const clang::ValueDecl *var = nullptr; // the method, for its object
    std::set<std::string> members;
    std::set<std::pair<std::string, uint32_t>> handedTo;
    bool whole = false;
    bool escapes = false; // mentioned in a way nothing here follows
    bool touched = false; // more than tested and returned
    bool returned = false;
    std::vector<const clang::Expr *> values; // what the variable holds
  };

  static bool isCallbackField(const clang::ValueDecl *decl) {
    const auto *field = llvm::dyn_cast_or_null<clang::FieldDecl>(decl);
    return field && field->getType()->isFunctionPointerType();
  }

  Object *objectOf(const clang::Expr *expr) {
    expr = stripCasts(expr);
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr);
    if (!ref && !llvm::isa<clang::CXXThisExpr>(expr))
      return nullptr;
    auto it = objects_.find(ref ? ref->getDecl() : fn_);
    return it == objects_.end() ? nullptr : &it->second;
  }

  // What a member is reached through: p in p->close and in (*p).close.
  static const clang::Expr *baseOf(const clang::MemberExpr *member) {
    const clang::Expr *base = member->getBase()->IgnoreParens();
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(base);
        op && op->getOpcode() == clang::UO_Deref && !member->isArrow())
      return op->getSubExpr();
    return base;
  }

  // The object a member of which an argument points into: &object->member.
  Object *objectInto(const clang::Expr *arg) {
    arg = stripCasts(arg);
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(arg);
        op && op->getOpcode() == clang::UO_AddrOf)
      arg = op->getSubExpr()->IgnoreParens();
    else if (!arg->getType()->isArrayType())
      return nullptr; // a member's value
    while (const auto *member = llvm::dyn_cast<clang::MemberExpr>(arg)) {
      if (member->isArrow())
        return objectOf(member->getBase());
      arg = member->getBase()->IgnoreParens();
    }
    return nullptr;
  }

  static const clang::RecordDecl *recordBehind(clang::QualType pointer) {
    const clang::RecordDecl *record =
        pointer->getPointeeType()->getAsRecordDecl();
    return record && record->getDefinition() ? record->getDefinition()
                                             : record;
  }

  // Two C files can each define their own struct of one name.
  std::string recordKey(const clang::RecordDecl *record) {
    std::string key = names_.key(record).str();
    const clang::SourceManager &sm = context_.getSourceManager();
    const clang::SourceLocation loc =
        sm.getExpansionLoc(record->getLocation());
    if (!key.empty() && !context_.getLangOpts().CPlusPlus &&
        sm.isWrittenInMainFile(loc))
      key += "|" + names_.at(loc);
    return key;
  }

  static bool pointsToRecord(clang::QualType type) {
    const auto *pointer = type->getAs<clang::PointerType>();
    return pointer && pointer->getPointeeType()->isRecordType();
  }

  void start(const clang::NamedDecl *at) {
    at_ = at;
    fn_ = llvm::dyn_cast<clang::FunctionDecl>(at);
    objects_.clear();
    results_.clear();
    handled_.clear();
    writes_.clear();
    order_.clear();
    keptMembers_.clear();
    kept_.clear();
    returns_.clear();
    conditions_.clear();
  }

  void function(const clang::FunctionDecl *fn) {
    start(fn);
    if (const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(fn);
        method && method->isInstance() &&
        std::any_of(method->getParent()->field_begin(),
                    method->getParent()->field_end(), isCallbackField))
      track(method);
    for (const clang::ParmVarDecl *param : fn->parameters())
      if (pointsToRecord(param->getType()))
        track(param);
    forEachStmt(fn, [&](const clang::Stmt *stmt) {
      conditions_.survey(stmt);
      if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt))
        for (const clang::Decl *decl : decls->decls())
          if (const auto *var = llvm::dyn_cast<clang::VarDecl>(decl);
              var && var->isLocalVarDecl() && !var->isStaticLocal() &&
              pointsToRecord(var->getType())) {
            track(var);
            if (var->hasInit())
              assign(objects_[var], var->getInit());
          }
    });
    scan(fn);
    finish();
  }

  template <class Root> void scan(const Root *root) {
    forEachStmt(root, [&](const clang::Stmt *stmt) {
      forEachWrite(stmt, [&](const clang::Expr *target, const clang::Expr *) {
        if (const auto *member =
                llvm::dyn_cast<clang::MemberExpr>(target->IgnoreParens());
            member && isCallbackField(member->getMemberDecl())) {
          writes_.insert(member);
          set(member);
        }
      });
    });
    forEachStmt(root, [&](const clang::Stmt *stmt) { read(stmt); });
    // Every other mention of the pointer: compared, tested and followed
    // are harmless; anything else may set what this function does not.
    forEachStmt(root, [&](const clang::Stmt *stmt) { otherUses(stmt); });
  }

  void finish() {
    // q = p; q->close = f; sets it in what p points to. Chains of locals are
    // short: a few rounds follow them.
    for (unsigned round = 0; round < 4; ++round)
      for (const clang::ValueDecl *var : order_) {
        const Object &alias = objects_[var];
        for (const clang::Expr *value : alias.values)
          if (Object *object = objectOf(value); object && object != &alias) {
            object->whole = object->whole || alias.whole;
            object->returned = object->returned || alias.returned;
            object->touched = object->touched || alias.touched;
            object->escapes = object->escapes || alias.escapes;
            object->members.insert(alias.members.begin(), alias.members.end());
            object->handedTo.insert(alias.handedTo.begin(),
                                    alias.handedTo.end());
          }
      }
    for (const clang::ValueDecl *var : order_)
      emit(objects_[var]);
    for (const auto &[from, object] : results_)
      result(from, object);
    for (const auto &[from, only] : returns_) {
      out_.num(kReturns);
      out_.str(names_.key(fn_));
      out_.str(from);
      out_.num(only);
    }
    if (keptMembers_.empty() && kept_.empty())
      return;
    out_.num(kKept);
    out_.num(keptMembers_.size());
    for (const std::string &member : keptMembers_)
      out_.str(member);
    out_.num(kept_.size());
    for (const auto &[record, callee, index] : kept_) {
      out_.str(record);
      out_.str(callee);
      out_.num(index);
    }
  }

  void track(const clang::ValueDecl *var) {
    objects_[var].var = var;
    order_.push_back(var);
  }

  void assign(Object &object, const clang::Expr *value) {
    if (const auto *list = llvm::dyn_cast<clang::InitListExpr>(value)) {
      if (list->getNumInits() == 1) // Ops *p{value}
        assign(object, list->getInit(0));
      return;
    }
    if (value->isNullPointerConstant(
            context_, clang::Expr::NPC_ValueDependentIsNotNull))
      return;
    if (const auto *pick =
            llvm::dyn_cast<clang::ConditionalOperator>(stripCasts(value))) {
      assign(object, pick->getTrueExpr());
      assign(object, pick->getFalseExpr());
      return;
    }
    object.values.push_back(value);
    if (objectOf(value))
      handled(value); // what the alias does is added to it at the end
  }

  void handled(const clang::Expr *expr) {
    handled_.insert(stripCasts(expr));
  }

  void read(const clang::Stmt *stmt) {
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      if (op->getOpcode() == clang::BO_Assign) {
        if (Object *object = objectOf(op->getLHS())) {
          assign(*object, op->getRHS());
          handled(op->getLHS());
        }
        replaced(op->getLHS());
      } else if (op->isComparisonOp() || op->isLogicalOp()) {
        for (const clang::Expr *side : {op->getLHS(), op->getRHS()})
          if (objectOf(side))
            handled(side);
      }
    } else if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(stmt)) {
      if (const clang::Expr *base = baseOf(member);
          Object *object = objectOf(base)) {
        object->touched = true;
        handled(base);
      }
    } else if (const auto *cast =
                   llvm::dyn_cast<clang::ImplicitCastExpr>(stmt)) {
      // Its value is taken; naming a member alone reads nothing.
      const auto *member =
          llvm::dyn_cast<clang::MemberExpr>(cast->getSubExpr()->IgnoreParens());
      if (cast->getCastKind() == clang::CK_LValueToRValue && member &&
          isCallbackField(member->getMemberDecl()) &&
          !writes_.contains(member))
        fieldRead(member);
    } else if (const auto *at =
                   llvm::dyn_cast<clang::ArraySubscriptExpr>(stmt)) {
      if (Object *object = objectOf(at->getBase()))
        object->whole = true; // p[0].close = f
    } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
      if (const auto *op = llvm::dyn_cast<clang::CXXOperatorCallExpr>(call);
          op && op->getOperator() == clang::OO_Equal)
        replaced(op->getArg(0));
      readCall(call);
    } else if (const auto *made =
                   llvm::dyn_cast<clang::CXXConstructExpr>(stmt)) {
      const clang::CXXConstructorDecl *callee = made->getConstructor();
      pass(callee, {made->getArgs(), made->getNumArgs()},
           names_.key(callee).empty() ||
               names_.inSystemHeader(callee->getLocation()));
    } else if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(stmt)) {
      if (const clang::Expr *value = ret->getRetValue())
        returned(value);
    } else if (const auto *test = llvm::dyn_cast<clang::IfStmt>(stmt)) {
      if (objectOf(test->getCond()))
        handled(test->getCond());
    } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      if (Object *object = objectOf(op->getSubExpr())) {
        if (op->getOpcode() == clang::UO_LNot)
          handled(op->getSubExpr());
        else if (op->getOpcode() == clang::UO_AddrOf)
          object->whole = true; // init(&p) may set what it points to
      }
    } else if (const auto *freed = llvm::dyn_cast<clang::CXXDeleteExpr>(stmt)) {
      if (objectOf(freed->getArgument()))
        handled(freed->getArgument());
    } else if (const auto *cond =
                   llvm::dyn_cast<clang::ConditionalOperator>(stmt)) {
      if (objectOf(cond->getCond()))
        handled(cond->getCond());
    }
  }

  // *p = value: every member.
  void replaced(const clang::Expr *target) {
    const auto *deref =
        llvm::dyn_cast<clang::UnaryOperator>(target->IgnoreParens());
    if (!deref || deref->getOpcode() != clang::UO_Deref)
      return;
    if (Object *object = objectOf(deref->getSubExpr()))
      object->whole = true;
    else
      keep(deref->getSubExpr(), "", 0);
  }

  // What make() returned, in make()->close = f.
  Object *resultOf(const clang::Expr *pointer) {
    if (!llvm::isa<clang::CallExpr>(stripCasts(pointer)) || indirect(pointer))
      return nullptr;
    const std::string from = sourceOf(pointer);
    return from.empty() || from == kUncleared ? nullptr : &results_[from];
  }

  // Whether an object can be from any factory: held elsewhere, or returned
  // by a call that does not say which function it reaches.
  bool fromAnywhere(const clang::Expr *value) {
    if (objectOf(value))
      return false; // an alias
    value = stripCasts(value);
    if (llvm::isa<clang::CXXNewExpr>(value) || variableIn(value))
      return variableIn(value) && !isLocal(variableIn(value));
    if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(value))
      return op->getOpcode() != clang::UO_AddrOf;
    return !llvm::isa<clang::CallExpr>(value) || indirect(value);
  }

  static bool isLocal(const clang::VarDecl *var) {
    return var->isLocalVarDeclOrParm() && !var->isStaticLocal();
  }

  // A call that does not say which function it reaches.
  static bool indirect(const clang::Expr *value) {
    const auto *call = llvm::dyn_cast<clang::CallExpr>(stripCasts(value));
    return call && (!calleeOf(call) || isDispatched(call));
  }

  void set(const clang::MemberExpr *member) {
    const std::string key = names_.key(member->getMemberDecl()).str();
    const clang::Expr *base = baseOf(member);
    Object *object = objectOf(base);
    if (!object)
      object = resultOf(base);
    if (object) {
      object->members.insert(key);
      return;
    }
    if (llvm::isa<clang::CXXNewExpr>(stripCasts(base)))
      return; // (new Ops)->close = f says nothing of others
    // owner->ops->close = f. Not ops.close of a variable or a member that
    // is no pointer: those are not from an allocation of their own.
    const auto *ref =
        llvm::dyn_cast<clang::DeclRefExpr>(base->IgnoreParens());
    if (base->getType()->isPointerType() ||
        (ref && ref->getDecl()->getType()->isReferenceType()))
      keptMembers_.insert(key);
  }

  // Something is done to an object that no local pointer names.
  void keep(const clang::Expr *pointer, llvm::StringRef callee,
            uint32_t index) {
    pointer = stripCasts(pointer);
    if (llvm::isa<clang::UnaryOperator>(pointer) ||
        !pointsToRecord(pointer->getType()))
      return; // &variable
    if (Object *object = resultOf(pointer)) {
      if (callee.empty())
        object->whole = true;
      else
        object->handedTo.emplace(callee.str(), index);
      return;
    }
    if (!fromAnywhere(pointer))
      return;
    if (const std::string key = recordKey(recordBehind(pointer->getType()));
        !key.empty())
      kept_.insert({key, callee.str(), index});
  }

  void returned(const clang::Expr *value) {
    const clang::QualType type = fn_->getReturnType();
    if (!pointsToRecord(type) && !type->isVoidPointerType()) {
      if (objectOf(value) && (type->isBooleanType() || type->isVoidType()))
        handled(value);
      return;
    }
    if (Object *object = objectOf(value)) {
      object->returned = true;
      handled(value);
      return;
    }
    const clang::Expr *whole = value;
    value = stripCasts(value);
    if (value->isNullPointerConstant(
            context_, clang::Expr::NPC_ValueDependentIsNotNull))
      return;
    if (const auto *pick = llvm::dyn_cast<clang::ConditionalOperator>(value)) {
      returned(pick->getTrueExpr());
      returned(pick->getFalseExpr());
      return;
    }
    // return allocate(size): the function is an allocator if that is.
    returns_.insert({sourceOf(whole), true});
  }

  // The name a call's callee has in the facts, "" when it cannot allocate.
  std::string allocator(const clang::CallExpr *call,
                        const clang::FunctionDecl *callee) {
    const llvm::StringRef name = plainName(callee);
    if (leavesMemoryUncleared(name))
      return name.contains("kmalloc") || name.contains("kvmalloc")
                 ? (mayClear(call) ? "" : kUncleared)
                 : kUncleared;
    if (names_.inSystemHeader(callee->getLocation()))
      return {};
    return names_.key(callee).str();
  }

  // Whether the flags of a kernel allocation, its second argument, have
  // __GFP_ZERO, or are in a variable that may.
  bool mayClear(const clang::CallExpr *call) const {
    return call->getNumArgs() < 2 || namesZero(call->getArg(1));
  }

  bool namesZero(const clang::Expr *flags, unsigned depth = 0) const {
    const clang::SourceManager &sm = context_.getSourceManager();
    bool clears = false;
    forEachStmt(flags, [&](const clang::Stmt *inner) {
      if (const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(inner)) {
        const auto *var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl());
        if (var && var->getType().isConstQualified() && var->hasInit() &&
            depth < 4)
          clears = clears || namesZero(var->getInit(), depth + 1);
        else
          clears = clears || var ||
                   ref->getDecl()->getNameAsString().find("ZERO") !=
                       std::string::npos;
      }
      clears = clears || llvm::isa<clang::MemberExpr>(inner);
      for (clang::SourceLocation loc = inner->getBeginLoc();
           loc.isMacroID() && !clears; loc = sm.getImmediateMacroCallerLoc(loc))
        clears = clang::Lexer::getImmediateMacroName(loc, sm,
                                                     context_.getLangOpts())
                     .contains("ZERO");
    });
    return clears;
  }

  void readCall(const clang::CallExpr *call) {
    const clang::FunctionDecl *callee = calleeOf(call);
    const llvm::StringRef key = callee ? names_.key(callee) : "";
    const bool unseen =
        key.empty() || names_.inSystemHeader(callee->getLocation());
    // object->init()
    if (const auto *member = llvm::dyn_cast<clang::CXXMemberCallExpr>(call))
      if (const auto *named = llvm::dyn_cast<clang::MemberExpr>(
              member->getCallee()->IgnoreParens());
          named && !key.empty() &&
          (named->isArrow() || baseOf(named)->getType()->isPointerType())) {
        const clang::Expr *base = baseOf(named);
        if (Object *object = objectOf(base)) {
          if (unseen || isDispatched(call))
            object->whole = true;
          else
            object->handedTo.emplace(key.str(), kThis);
        } else {
          keep(base, isDispatched(call) ? "" : key, kThis);
        }
      }
    const llvm::ArrayRef<const clang::Expr *> args =
        callee ? argumentsOf(call, callee)
               : llvm::ArrayRef<const clang::Expr *>(call->getArgs(),
                                                     call->getNumArgs());
    pass(callee, args, unseen || isDispatched(call));
    if (callee)
      return;
    // finish(owner->ops), but not owner->ops->close(owner->ops).
    const auto *through = llvm::dyn_cast<clang::MemberExpr>(
        call->getCallee()->IgnoreParenImpCasts());
    for (const clang::Expr *arg : args)
      if (!objectOf(arg) &&
          !(through && pointsToRecord(stripCasts(arg)->getType()) &&
            recordBehind(stripCasts(arg)->getType()) ==
                through->getMemberDecl()->getDeclContext()))
        keep(arg, "", 0);
  }

  // Objects given to a function; `unseen` when its body is not known.
  void pass(const clang::FunctionDecl *callee,
            llvm::ArrayRef<const clang::Expr *> args, bool unseen) {
    const llvm::StringRef name = plainName(callee);
    const bool frees = isOneOf(name, {"free", "kfree", "vfree", "kvfree"});
    const llvm::StringRef key = callee ? names_.key(callee) : "";
    for (unsigned i = 0; i < args.size(); ++i) {
      Object *object = objectOf(args[i]);
      if (!object) {
        // init(*object): what a reference reaches is not followed.
        if (const auto *op =
                llvm::dyn_cast<clang::UnaryOperator>(stripCasts(args[i]));
            op && op->getOpcode() == clang::UO_Deref && takesReference(callee, i))
          if (Object *referred = objectOf(op->getSubExpr());
              referred || (referred = resultOf(op->getSubExpr())))
            referred->whole = true;
        // memset(&object->first, 0, ...) goes on to the members after it.
        if (Object *into = objectInto(args[i]);
            into && (unseen || isOneOf(name, {"memset", "memcpy", "memmove"})))
          into->whole = true;
        // init(owner->ops)
        if (!key.empty() && !frees)
          keep(args[i], unseen ? "" : key, i);
        continue;
      }
      handled(args[i]);
      if (frees)
        continue;
      object->touched = true;
      if (unseen || i >= callee->getNumParams() ||
          !callee->getParamDecl(i)->getType()->isPointerType())
        object->whole = true;
      else
        object->handedTo.emplace(key.str(), i);
    }
  }

  static bool takesReference(const clang::FunctionDecl *callee, unsigned i) {
    if (!callee || i >= callee->getNumParams())
      return true;
    const clang::QualType type = callee->getParamDecl(i)->getType();
    return type->isReferenceType() &&
           !type.getNonReferenceType().isConstQualified();
  }

  void otherUses(const clang::Stmt *stmt) {
    const auto *expr = llvm::dyn_cast<clang::Expr>(stmt);
    if (!expr || handled_.contains(expr) ||
        !llvm::isa<clang::DeclRefExpr, clang::CXXThisExpr>(expr))
      return;
    if (Object *object = objectOf(expr))
      object->escapes = true;
  }

  // Whether another member says if this one is there to be read.
  bool guarded(const clang::MemberExpr *member) const {
    bool other = false;
    const auto look = [&](const clang::Expr *condition) {
      if (condition) // a loop without one says nothing of the member
        forEachStmt(condition, [&](const clang::Stmt *inner) {
          const auto *read = llvm::dyn_cast<clang::MemberExpr>(inner);
          other = other ||
                  (read && !isCallbackField(read->getMemberDecl()) &&
                   llvm::isa<clang::FieldDecl>(read->getMemberDecl()) &&
                   context_.getSourceManager().isBeforeInTranslationUnit(
                       read->getBeginLoc(), member->getBeginLoc()));
        });
    };
    conditions_.around(member, look);
    for (const auto &[condition, at] : conditions_.tests())
      if (context_.getSourceManager().isBeforeInTranslationUnit(
              at, member->getBeginLoc()))
        look(condition);
    return other;
  }

  void fieldRead(const clang::MemberExpr *member) {
    const llvm::StringRef key = names_.key(member->getMemberDecl());
    if (key.empty() || reads_.contains(key) || guarded(member))
      return;
    reads_.insert(key);
    out_.num(kRead);
    out_.str(key);
    out_.str(at_->getQualifiedNameAsString());
    out_.str(names_.at(member->getMemberLoc()));
  }

  void record(const clang::RecordDecl *decl) {
    decl = decl->getDefinition();
    const std::string key = recordKey(decl);
    if (key.empty() || !records_.insert(key).second)
      return;
    std::vector<const clang::FieldDecl *> members;
    for (const clang::FieldDecl *field : decl->fields())
      if (isCallbackField(field)) // malloc runs no initializer either
        members.push_back(field);
    out_.num(kRecord);
    out_.str(key);
    out_.num(members.size());
    for (const clang::FieldDecl *field : members) {
      out_.str(names_.key(field));
      out_.str(field->getName());
    }
  }

  void emit(const Object &object) {
    const auto *param = llvm::dyn_cast<clang::ParmVarDecl>(object.var);
    // A parameter nothing is set through is recorded too: a function no
    // fact describes has no body here, and may set anything.
    if (param || object.var == fn_) {
      if (object.returned)
        returns_.insert({std::string(), true});
      header(kParam);
      out_.num(param ? param->getFunctionScopeIndex() : kThis);
      body(object, object.whole || object.escapes);
    }
    std::string from;
    for (const clang::Expr *value : object.values) {
      if (fromAnywhere(value)) {
        keptMembers_.insert(object.members.begin(), object.members.end());
        const std::string key =
            recordKey(recordBehind(object.var->getType()));
        if (object.whole || object.escapes)
          kept_.insert({key, "", 0});
        for (const auto &[callee, index] : object.handedTo)
          kept_.insert({key, callee, index});
      }
      from = sourceOf(value);
      if (object.returned)
        returns_.insert({from, !object.touched && !object.escapes});
      if (!from.empty() && from != kUncleared)
        result(from, object);
    }
    if (param || object.var == fn_ || object.values.size() != 1 ||
        from.empty())
      return;
    const clang::QualType type =
        object.var->getType()->getAs<clang::PointerType>()->getPointeeType();
    const clang::RecordDecl *decl = type->getAsRecordDecl();
    if (!object.returned || !decl->getDefinition() ||
        decl->isDependentContext() || decl->isUnion())
      return;
    decl = decl->getDefinition();
    record(decl);
    header(kFresh);
    out_.str(from);
    out_.str(recordKey(decl));
    out_.str(type.getUnqualifiedType().getAsString(
        context_.getPrintingPolicy()));
    out_.str(names_.at(object.values.front()->getExprLoc()));
    out_.str(reportScope(fn_));
    out_.str(fn_->isTemplateInstantiation() ? names_.key(fn_)
                                            : llvm::StringRef());
    body(object, object.whole || object.escapes);
  }

  void header(uint32_t origin) {
    out_.num(kObject);
    out_.str(names_.key(at_));
    out_.str(at_->getQualifiedNameAsString());
    out_.num(origin);
  }

  void body(const Object &object, bool whole) {
    out_.num(whole);
    out_.num(object.members.size());
    for (const std::string &member : object.members)
      out_.str(member);
    out_.num(object.handedTo.size());
    for (const auto &[callee, index] : object.handedTo) {
      out_.str(callee);
      out_.num(index);
    }
  }

  // What this function does to an object `from` returned. One it stores
  // keeps what it has.
  void result(llvm::StringRef from, const Object &object) {
    header(kResult);
    out_.str(from);
    body(object, object.whole);
  }

  // The allocator an object comes from: kUncleared, or a function's key.
  std::string sourceOf(const clang::Expr *value) {
    const clang::Expr *whole = value;
    value = stripCasts(value);
    // ({ void *result; ... result = allocate(size); result; })
    if (const clang::VarDecl *var = variableIn(value)) {
      std::set<std::string> from;
      bool inside = false;
      unsigned mentions = 0; // but for assignments to it
      forEachStmt(whole, [&](const clang::Stmt *stmt) {
        const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(stmt);
        mentions += ref && ref->getDecl() == var;
        if (const auto *decls = llvm::dyn_cast<clang::DeclStmt>(stmt))
          for (const clang::Decl *decl : decls->decls())
            inside = inside || decl == var;
        const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt);
        if (op && op->getOpcode() == clang::BO_Assign &&
            variableIn(op->getLHS()) == var) {
          from.insert(sourceOf(op->getRHS()));
          --mentions;
        }
      });
      if (inside && var->hasInit())
        from.insert(sourceOf(var->getInit()));
      // The last one is the value; another may clear or fill the memory.
      return inside && mentions == 1 && from.size() == 1 ? *from.begin()
                                                         : std::string();
    }
    if (const auto *made = llvm::dyn_cast<clang::CXXNewExpr>(value)) {
      // new T for a T without a constructor that does something leaves the
      // memory as it was; new T() and new T{} clear it.
      const clang::CXXConstructExpr *built = made->getConstructExpr();
      const bool untouched =
          made->getNumPlacementArgs() == 0 && !made->isArray() &&
          (built ? built->getConstructor()->isTrivial() &&
                       built->getConstructor()->isDefaultConstructor() &&
                       !built->requiresZeroInitialization()
                 : !made->hasInitializer());
      return untouched ? kUncleared : std::string();
    }
    const auto *call = llvm::dyn_cast<clang::CallExpr>(value);
    const clang::FunctionDecl *callee = call ? calleeOf(call) : nullptr;
    return callee && !isDispatched(call) ? allocator(call, callee)
                                         : std::string();
  }

  clang::ASTContext &context_;
  FactNames names_;
  FactWriter &out_;
  const clang::NamedDecl *at_ = nullptr;
  const clang::FunctionDecl *fn_ = nullptr; // null in an initializer
  llvm::DenseMap<const clang::ValueDecl *, Object> objects_;
  std::vector<const clang::ValueDecl *> order_;
  std::map<std::string, Object> results_; // by the function they are from
  // What is done to objects no local pointer names.
  std::set<std::string> keptMembers_;
  std::set<std::tuple<std::string, std::string, uint32_t>> kept_;
  std::set<std::pair<std::string, bool>> returns_;
  Conditions conditions_;
  llvm::DenseSet<const clang::Expr *> handled_;
  llvm::DenseSet<const clang::MemberExpr *> writes_;
  llvm::StringSet<> functions_;
  llvm::StringSet<> records_;
  llvm::StringSet<> reads_;
};

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

struct Setting {
  bool whole = false;
  std::set<llvm::StringRef> members;
  std::set<std::string> handedTo; // parameters: "fn#index"
};

struct Factory {
  llvm::StringRef fn;
  llvm::StringRef fnName;
  llvm::StringRef allocator;
  llvm::StringRef record;
  llvm::StringRef recordName;
  llvm::StringRef site;
  llvm::StringRef scope;
  llvm::StringRef instance; // of a template: which
  Setting set;
};

struct ReadFact {
  llvm::StringRef fnName;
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
    settleAllocators();
    settleSettings();
    settleKept();
    // One function has a fact in every TU that includes its header. Two
    // instances of a template at one place can set different members.
    std::map<std::tuple<llvm::StringRef, llvm::StringRef, llvm::StringRef, bool,
                        std::set<llvm::StringRef>>,
             std::vector<const Factory *>>
        factories;
    for (const auto &[fn, from] : returns_)
      for (const auto &source : from)
        returnedBy_[source.first].push_back(fn);
    for (Factory &factory : factories_) {
      const auto members = records_.find(factory.record);
      if (members == records_.end() || members->second.empty() ||
          !allocators_.count(factory.allocator.str()))
        continue;
      const std::set<std::string> to = std::move(factory.set.handedTo);
      factory.set.handedTo.clear();
      for (const std::string &callee : to)
        adopt(factory.set, callee);
      factories[{factory.site, factory.record, factory.instance,
                 factory.set.whole,
                 factory.set.members}]
          .push_back(&factory);
    }
    // The members each leaves unset, and how many set each.
    std::map<llvm::StringRef, std::pair<unsigned, unsigned>> peers;
    std::vector<std::pair<const Factory *, Member>> unset;
    for (const auto &[at, copies] : factories) {
      const Setting set = everythingSet(copies);
      auto members = records_.find(std::get<1>(at));
      if (set.whole || members == records_.end())
        continue;
      for (const Member &member : members->second) {
        auto &[setters, all] = peers[member.key];
        ++all;
        if (set.members.count(member.key))
          ++setters;
        else
          unset.push_back({copies.front(), member});
      }
    }
    std::set<std::pair<llvm::StringRef, llvm::StringRef>> reported;
    for (const auto &[factory, member] : unset) {
      const auto reader = reads_.find(member.key);
      if (reader == reads_.end() || kept_.members.count(member.key) ||
          keptWhole_.count(factory->record) ||
          !reported.insert({factory->site, member.key}).second)
        continue;
      report(*factory, member, reader->second, peers[member.key],
             diagnostics);
    }
  }

private:
  struct Member {
    llvm::StringRef key;
    llvm::StringRef name;
  };

  void read(llvm::StringRef bytes) {
    FactReader in(bytes);
    while (in.more()) {
      switch (in.u32()) {
      case kObject: {
        Factory object;
        object.fn = in.str();
        object.fnName = in.str();
        const uint32_t origin = in.u32();
        uint32_t param = 0;
        if (origin == kParam) {
          param = in.u32();
        } else if (origin == kFresh) {
          object.allocator = in.str();
          object.record = in.str();
          object.recordName = in.str();
          object.site = in.str();
          object.scope = in.str();
          object.instance = in.str();
        } else {
          object.allocator = in.str();
        }
        object.set.whole = in.num() != 0;
        const uint64_t members = in.num();
        for (uint64_t i = 0; i < members && in.ok(); ++i)
          object.set.members.insert(in.str());
        const uint64_t handed = in.num();
        for (uint64_t i = 0; i < handed && in.ok(); ++i) {
          const llvm::StringRef callee = in.str();
          object.set.handedTo.insert(parameter(callee, in.u32()));
        }
        if (!in.ok())
          return;
        if (origin == kParam)
          merge(parameters_[parameter(object.fn, param)], object.set);
        else if (origin == kFresh)
          factories_.push_back(std::move(object));
        else
          merge(results_[object.allocator.str()], object.set);
        break;
      }
      case kRecord: {
        const llvm::StringRef key = in.str();
        const uint64_t n = in.num();
        std::vector<Member> members;
        for (uint64_t i = 0; i < n && in.ok(); ++i) {
          Member member;
          member.key = in.str();
          member.name = in.str();
          members.push_back(member);
        }
        if (!in.ok())
          return;
        records_.try_emplace(key, std::move(members));
        break;
      }
      case kRead: {
        const llvm::StringRef member = in.str();
        ReadFact fact;
        fact.fnName = in.str();
        fact.site = in.str();
        if (!in.ok())
          return;
        auto [it, added] = reads_.try_emplace(member, fact);
        if (!added && fact.site < it->second.site)
          it->second = fact;
        break;
      }
      case kReturns: {
        const llvm::StringRef fn = in.str();
        const llvm::StringRef from = in.str();
        const bool only = in.num() != 0;
        if (in.ok())
          returns_[fn.str()].insert({from.str(), only});
        break;
      }
      case kKept: {
        const uint64_t members = in.num();
        for (uint64_t i = 0; i < members && in.ok(); ++i)
          if (const llvm::StringRef member = in.str(); in.ok())
            kept_.members.insert(member);
        const uint64_t handed = in.num();
        for (uint64_t i = 0; i < handed && in.ok(); ++i) {
          const llvm::StringRef record = in.str();
          const llvm::StringRef callee = in.str();
          const uint32_t param = in.u32();
          if (!in.ok())
            return;
          if (callee.empty())
            keptWhole_.insert(record);
          else
            keptBy_.emplace(record, parameter(callee, param));
        }
        break;
      }
      default:
        return;
      }
    }
  }

  static std::string parameter(llvm::StringRef fn, uint32_t index) {
    return (fn + "#" + llvm::Twine(index)).str();
  }

  static bool merge(Setting &into, const Setting &from, bool handoffs = true) {
    const bool whole = into.whole;
    const size_t members = into.members.size();
    into.whole = into.whole || from.whole;
    into.members.insert(from.members.begin(), from.members.end());
    if (handoffs)
      into.handedTo.insert(from.handedTo.begin(), from.handedTo.end());
    return into.whole != whole || into.members.size() != members;
  }

  // The functions whose result is memory nobody cleared: the C library's,
  // and those that only return another's.
  void settleAllocators() {
    allocators_.insert(kUncleared);
    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto &[fn, from] : returns_)
        if (!allocators_.count(fn) &&
            std::all_of(from.begin(), from.end(), [&](const auto &a) {
              return a.second && allocators_.count(a.first) != 0;
            })) {
          allocators_.insert(fn);
          changed = true;
        }
    }
  }

  // What each function sets through its parameter, its callees included.
  void settleSettings() {
    bool changed = true;
    while (changed) {
      changed = false;
      for (auto &[node, setting] : parameters_) {
        const std::set<std::string> to = setting.handedTo;
        for (const std::string &callee : to)
          changed = adopt(setting, callee) || changed;
      }
    }
  }

  // What is done to objects where they are kept, whoever made them.
  void settleKept() {
    for (const auto &[record, callee] : keptBy_) {
      Setting by;
      adopt(by, callee);
      if (by.whole)
        keptWhole_.insert(record);
      kept_.members.insert(by.members.begin(), by.members.end());
    }
  }

  // A parameter no fact describes is one of a function without an indexed
  // body: it may set anything.
  bool adopt(Setting &setting, const std::string &callee) const {
    auto it = parameters_.find(callee);
    if (it == parameters_.end()) {
      const bool before = setting.whole;
      setting.whole = true;
      return !before;
    }
    return merge(setting, it->second, /*handoffs=*/false);
  }

  Setting everythingSet(const std::vector<const Factory *> &copies) const {
    Setting out = copies.front()->set;
    // A caller may finish the object it was given, also one that got it
    // from a function that returns the factory's result.
    std::set<std::string> sources;
    std::vector<std::string> next;
    for (const Factory *copy : copies)
      next.push_back(copy->fn.str());
    while (!next.empty()) {
      const std::string source = std::move(next.back());
      next.pop_back();
      if (!sources.insert(source).second)
        continue;
      if (auto it = returnedBy_.find(source); it != returnedBy_.end())
        next.insert(next.end(), it->second.begin(), it->second.end());
    }
    for (const std::string &source : sources) {
      auto it = results_.find(source);
      if (it == results_.end())
        continue;
      Setting later = it->second;
      const std::set<std::string> to = later.handedTo;
      for (const std::string &callee : to)
        adopt(later, callee);
      merge(out, later);
    }
    return out;
  }

  void report(const Factory &factory, const Member &member,
              const ReadFact &reader, std::pair<unsigned, unsigned> peers,
              std::vector<Diagnostic> &diagnostics) {
    Diagnostic diag;
    diag.callLocation = factory.site.str();
    diag.message = "A function pointer is left uninitialized: " +
                   factory.fnName.str() + " returns a '" +
                   factory.recordName.str() +
                   "' from memory that is not cleared and never sets '" +
                   member.name.str() + "', which " + reader.fnName.str() +
                   " reads at " + reader.site.str() + ".";
    if (peers.first)
      diag.message += " " + std::to_string(peers.first) + " of the " +
                      std::to_string(peers.second) +
                      " functions that allocate one set it.";
    else
      diag.message += " No function that allocates one sets it.";
    diag.entities = {factory.fnName.str(), member.name.str()};
    diag.scope = factory.scope.str();
    if (!complete_) {
      diag.message += " Not proven: a translation unit failed to parse, and "
                      "may set it.";
      diag.note = true;
    }
    diagnostics.push_back(std::move(diag));
  }

  bool complete_;
  std::vector<Factory> factories_;
  std::map<std::string, Setting> parameters_;
  std::map<std::string, Setting> results_;
  llvm::StringMap<std::vector<Member>> records_;
  llvm::StringMap<ReadFact> reads_;
  // By function, with whether returning it is all that is done.
  std::map<std::string, std::set<std::pair<std::string, bool>>> returns_;
  std::map<std::string, std::vector<std::string>> returnedBy_;
  Setting kept_;
  std::set<llvm::StringRef> keptWhole_; // records
  std::set<std::pair<llvm::StringRef, std::string>> keptBy_;
  std::set<std::string> allocators_;
};

} // namespace

void collectCallbackFieldFacts(clang::ASTContext &context, FactWriter &out) {
  Collector(context, out).run();
}

void analyzeCallbackFields(const FactCheckInput &input,
                           std::vector<Diagnostic> &diagnostics) {
  Analysis(input).run(diagnostics);
}

} // namespace vycor

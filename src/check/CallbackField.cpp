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

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>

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
//              given to code nobody can see, so any member may be set
//   Record   str record, num n, n * (str member, str memberName)
//              the function-pointer members without an initializer
//   Read     str member, num call, str fnName, str site
//   Returns  str fn, str allocator
//              a function whose result is another function's
// ---------------------------------------------------------------------------

enum RecordKind : uint32_t { kObject = 1, kRecord, kRead, kReturns };
enum OriginKind : uint32_t { kParam = 0, kFresh = 1, kResult = 2 };

const char *const kUncleared = "malloc";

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
  }

private:
  struct Object {
    const clang::VarDecl *var = nullptr;
    std::set<std::string> members;
    std::set<std::pair<std::string, uint32_t>> handedTo;
    bool whole = false;
    bool returned = false;
    std::vector<const clang::Expr *> values; // what the variable holds
  };

  static bool isCallbackField(const clang::ValueDecl *decl) {
    const auto *field = llvm::dyn_cast_or_null<clang::FieldDecl>(decl);
    return field && field->getType()->isFunctionPointerType();
  }

  Object *objectOf(const clang::Expr *expr) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(stripCasts(expr));
    if (!ref)
      return nullptr;
    auto it = objects_.find(ref->getDecl());
    return it == objects_.end() ? nullptr : &it->second;
  }

  static bool pointsToRecord(clang::QualType type) {
    const auto *pointer = type->getAs<clang::PointerType>();
    return pointer && pointer->getPointeeType()->isRecordType();
  }

  void function(const clang::FunctionDecl *fn) {
    fn_ = fn;
    objects_.clear();
    handled_.clear();
    writes_.clear();
    order_.clear();
    elsewhere_ = {};
    made_.clear();
    for (const clang::ParmVarDecl *param : fn->parameters())
      if (pointsToRecord(param->getType()))
        track(param);
    forEachStmt(fn, [&](const clang::Stmt *stmt) {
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
    forEachStmt(fn, [&](const clang::Stmt *stmt) { read(stmt); });
    // Every other mention of the pointer: compared, tested and followed
    // are harmless; anything else may set what this function does not.
    forEachStmt(fn, [&](const clang::Stmt *stmt) { otherUses(stmt); });
    for (const clang::VarDecl *var : order_)
      emit(objects_[var]);
    // owner->ops = make(); owner->ops->close = f;
    if (!elsewhere_.members.empty() || !elsewhere_.handedTo.empty())
      for (const auto &from : made_)
        result(from.getKey(), elsewhere_);
  }

  void track(const clang::VarDecl *var) {
    objects_[var].var = var;
    order_.push_back(var);
  }

  void assign(Object &object, const clang::Expr *value) {
    if (value->isNullPointerConstant(
            context_, clang::Expr::NPC_ValueDependentIsNotNull))
      return;
    object.values.push_back(value);
  }

  void handled(const clang::Expr *expr) {
    handled_.insert(llvm::cast<clang::DeclRefExpr>(stripCasts(expr)));
  }

  void read(const clang::Stmt *stmt) {
    if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
      if (op->getOpcode() == clang::BO_Assign) {
        if (Object *object = objectOf(op->getLHS())) {
          assign(*object, op->getRHS());
          handled(op->getLHS());
        }
        if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(
                op->getLHS()->IgnoreParens());
            member && isCallbackField(member->getMemberDecl())) {
          writes_.insert(member);
          set(member);
        }
        // *p = value: every member.
        if (const auto *deref = llvm::dyn_cast<clang::UnaryOperator>(
                op->getLHS()->IgnoreParens());
            deref && deref->getOpcode() == clang::UO_Deref)
          if (Object *object = objectOf(deref->getSubExpr()))
            object->whole = true;
      } else if (op->isComparisonOp() || op->isLogicalOp()) {
        for (const clang::Expr *side : {op->getLHS(), op->getRHS()})
          if (objectOf(side))
            handled(side);
      }
    } else if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(stmt)) {
      if (objectOf(member->getBase()))
        handled(member->getBase());
      if (isCallbackField(member->getMemberDecl()) &&
          !writes_.contains(member))
        fieldRead(member);
    } else if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
      readCall(call);
    } else if (const auto *ret = llvm::dyn_cast<clang::ReturnStmt>(stmt)) {
      if (const clang::Expr *value = ret->getRetValue())
        returned(value);
    } else if (const auto *test = llvm::dyn_cast<clang::IfStmt>(stmt)) {
      if (objectOf(test->getCond()))
        handled(test->getCond());
    } else if (const auto *op = llvm::dyn_cast<clang::UnaryOperator>(stmt)) {
      if (op->getOpcode() == clang::UO_LNot && objectOf(op->getSubExpr()))
        handled(op->getSubExpr());
      // &ops->close: whoever gets it may set it.
      if (op->getOpcode() == clang::UO_AddrOf)
        if (const auto *member = llvm::dyn_cast<clang::MemberExpr>(
                op->getSubExpr()->IgnoreParens());
            member && isCallbackField(member->getMemberDecl()))
          set(member);
    } else if (const auto *cond =
                   llvm::dyn_cast<clang::ConditionalOperator>(stmt)) {
      if (objectOf(cond->getCond()))
        handled(cond->getCond());
    }
  }

  void set(const clang::MemberExpr *member) {
    Object *object = objectOf(member->getBase());
    (object ? *object : elsewhere_)
        .members.insert(names_.key(member->getMemberDecl()).str());
  }

  void returned(const clang::Expr *value) {
    if (Object *object = objectOf(value)) {
      object->returned = true;
      handled(value);
      return;
    }
    // return allocate(size): the function is an allocator if that is.
    const auto *call = llvm::dyn_cast<clang::CallExpr>(stripCasts(value));
    const clang::FunctionDecl *callee = call ? calleeOf(call) : nullptr;
    if (!callee || !fn_->getReturnType()->isPointerType())
      return;
    const std::string from = allocator(callee);
    if (from.empty())
      return;
    out_.num(kReturns);
    out_.str(names_.key(fn_));
    out_.str(from);
  }

  // The name a call's callee has in the facts, "" when it cannot allocate.
  std::string allocator(const clang::FunctionDecl *callee) {
    if (leavesMemoryUncleared(plainName(callee)))
      return kUncleared;
    if (names_.inSystemHeader(callee->getLocation()))
      return {};
    return names_.key(callee).str();
  }

  void readCall(const clang::CallExpr *call) {
    const clang::FunctionDecl *callee = calleeOf(call);
    const llvm::StringRef name = plainName(callee);
    const bool frees = isOneOf(name, {"free", "kfree", "vfree", "kvfree"});
    const llvm::StringRef key = callee ? names_.key(callee) : "";
    if (!key.empty() && pointsToRecord(call->getType()))
      made_.insert(key);
    const llvm::ArrayRef<const clang::Expr *> args =
        callee ? argumentsOf(call, callee)
               : llvm::ArrayRef<const clang::Expr *>(call->getArgs(),
                                                     call->getNumArgs());
    for (unsigned i = 0; i < args.size(); ++i) {
      Object *object = objectOf(args[i]);
      if (!object) {
        // init(owner->ops)
        if (!key.empty() && pointsToRecord(args[i]->getType()))
          elsewhere_.handedTo.emplace(key.str(), i);
        continue;
      }
      handled(args[i]);
      if (frees)
        continue;
      if (key.empty() || names_.inSystemHeader(callee->getLocation()) ||
          i >= callee->getNumParams() || isDispatched(call) ||
          !callee->getParamDecl(i)->getType()->isPointerType())
        object->whole = true;
      else
        object->handedTo.emplace(key.str(), i);
    }
  }

  void otherUses(const clang::Stmt *stmt) {
    const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(stmt);
    if (!ref || handled_.contains(ref))
      return;
    auto it = objects_.find(ref->getDecl());
    if (it != objects_.end())
      it->second.whole = true;
  }

  void fieldRead(const clang::MemberExpr *member) {
    const llvm::StringRef key = names_.key(member->getMemberDecl());
    if (key.empty() || !reads_.insert(key).second)
      return;
    out_.num(kRead);
    out_.str(key);
    out_.str(fn_->getQualifiedNameAsString());
    out_.str(names_.at(member->getMemberLoc()));
  }

  void record(const clang::RecordDecl *decl) {
    decl = decl->getDefinition();
    const llvm::StringRef key = names_.key(decl);
    if (key.empty() || !records_.insert(key).second)
      return;
    std::vector<const clang::FieldDecl *> members;
    for (const clang::FieldDecl *field : decl->fields())
      if (isCallbackField(field) && !field->hasInClassInitializer())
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
    std::string from;
    // A parameter nothing is set through is recorded too: a function no
    // fact describes has no body here, and may set anything.
    if (!param) {
      if (object.values.size() != 1) {
        for (const clang::Expr *value : object.values)
          if (const std::string one = sourceOf(value);
              !one.empty() && one != kUncleared)
            result(one, object);
        return;
      }
      from = sourceOf(object.values.front());
      if (from.empty())
        return;
    }
    const clang::QualType type =
        object.var->getType()->getAs<clang::PointerType>()->getPointeeType();
    const clang::RecordDecl *decl = type->getAsRecordDecl();
    if (param) {
      header(kParam);
      out_.num(param->getFunctionScopeIndex());
      body(object);
      return;
    }
    if (from != kUncleared)
      result(from, object);
    if (!object.returned || !decl->getDefinition() ||
        decl->isDependentContext())
      return;
    record(decl);
    header(kFresh);
    out_.str(from);
    out_.str(names_.key(decl));
    out_.str(type.getUnqualifiedType().getAsString(
        context_.getPrintingPolicy()));
    out_.str(names_.at(object.values.front()->getExprLoc()));
    out_.str(reportScope(fn_));
    body(object);
  }

  void header(uint32_t origin) {
    out_.num(kObject);
    out_.str(names_.key(fn_));
    out_.str(fn_->getQualifiedNameAsString());
    out_.num(origin);
  }

  void body(const Object &object) {
    out_.num(object.whole);
    out_.num(object.members.size());
    for (const std::string &member : object.members)
      out_.str(member);
    out_.num(object.handedTo.size());
    for (const auto &[callee, index] : object.handedTo) {
      out_.str(callee);
      out_.num(index);
    }
  }

  // What this function does to an object `from` returned.
  void result(llvm::StringRef from, const Object &object) {
    header(kResult);
    out_.str(from);
    body(object);
  }

  // The allocator an object comes from: kUncleared, or a function's key.
  std::string sourceOf(const clang::Expr *value) {
    value = stripCasts(value);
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
    return callee ? allocator(callee) : std::string();
  }

  clang::ASTContext &context_;
  FactNames names_;
  FactWriter &out_;
  const clang::FunctionDecl *fn_ = nullptr;
  llvm::DenseMap<const clang::ValueDecl *, Object> objects_;
  std::vector<const clang::VarDecl *> order_;
  // What is done to objects no local pointer names, and the functions whose
  // results those may be.
  Object elsewhere_;
  llvm::StringSet<> made_;
  llvm::DenseSet<const clang::DeclRefExpr *> handled_;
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
  std::vector<std::string> handedTo; // parameters: "fn#index"
};

struct Factory {
  llvm::StringRef fn;
  llvm::StringRef fnName;
  llvm::StringRef allocator;
  llvm::StringRef record;
  llvm::StringRef recordName;
  llvm::StringRef site;
  llvm::StringRef scope;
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
    // The members each factory leaves unset, and how many set each.
    std::map<llvm::StringRef, std::pair<unsigned, unsigned>> peers;
    std::vector<std::vector<Member>> unset(factories_.size());
    for (size_t i = 0; i < factories_.size(); ++i) {
      const Factory &factory = factories_[i];
      if (!allocators_.count(factory.allocator.str()))
        continue;
      const Setting set = everythingSet(factory);
      auto members = records_.find(factory.record);
      if (set.whole || members == records_.end())
        continue;
      for (const Member &member : members->second) {
        auto &[setters, all] = peers[member.key];
        ++all;
        if (set.members.count(member.key))
          ++setters;
        else
          unset[i].push_back(member);
      }
    }
    for (size_t i = 0; i < factories_.size(); ++i)
      for (const Member &member : unset[i]) {
        const auto reader = reads_.find(member.key);
        if (reader == reads_.end())
          continue;
        report(factories_[i], member, reader->second, peers[member.key],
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
          object.set.handedTo.push_back(parameter(callee, in.u32()));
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
        if (in.ok())
          returns_[fn.str()].insert(from.str());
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

  static bool merge(Setting &into, const Setting &from) {
    const bool whole = into.whole;
    const size_t members = into.members.size();
    into.whole = into.whole || from.whole;
    into.members.insert(from.members.begin(), from.members.end());
    into.handedTo.insert(into.handedTo.end(), from.handedTo.begin(),
                         from.handedTo.end());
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
            std::all_of(from.begin(), from.end(), [&](const std::string &a) {
              return allocators_.count(a) != 0;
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
        const std::vector<std::string> to = setting.handedTo;
        for (const std::string &callee : to)
          changed = adopt(setting, callee) || changed;
      }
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
    Setting from = it->second;
    from.handedTo.clear();
    return merge(setting, from);
  }

  Setting everythingSet(const Factory &factory) const {
    Setting out = factory.set;
    for (const std::string &callee : factory.set.handedTo)
      adopt(out, callee);
    // A caller may finish the object it was given, also one that got it
    // from a function that returns the factory's result.
    std::set<std::string> sources{factory.fn.str()};
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto &[fn, from] : returns_)
        for (const std::string &source : from)
          if (sources.count(source))
            changed = sources.insert(fn).second || changed;
    }
    for (const std::string &source : sources) {
      auto it = results_.find(source);
      if (it == results_.end())
        continue;
      Setting later = it->second;
      const std::vector<std::string> to = later.handedTo;
      for (const std::string &callee : to)
        adopt(later, callee);
      later.whole = false; // stored somewhere: it keeps what it has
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
  std::map<std::string, std::set<std::string>> returns_;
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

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

#include "vycor/check/FactAst.h"

#include "vycor/check/Indexer.h"

#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Index/USRGeneration.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallString.h"

namespace vycor {

llvm::StringRef FactNames::key(const clang::Decl *decl) {
  if (!decl)
    return {};
  decl = decl->getCanonicalDecl();
  auto [it, added] = keys_.try_emplace(decl);
  if (!added)
    return it->second;
  llvm::SmallString<128> usr;
  if (clang::index::generateUSRForDecl(decl, usr) || usr.empty())
    return it->second;
  std::string text(usr);
  const auto *named = llvm::dyn_cast<clang::NamedDecl>(decl);
  // Two C files can each define their own struct of one name.
  const auto *field = llvm::dyn_cast<clang::FieldDecl>(decl);
  const bool ownStruct = field && !context_.getLangOpts().CPlusPlus &&
                         sm_.isWrittenInMainFile(
                             sm_.getExpansionLoc(field->getLocation()));
  if (named && (ownStruct || !named->isExternallyVisible())) {
    const clang::FileID file =
        sm_.getFileID(sm_.getExpansionLoc(decl->getLocation()));
    const auto add = [&](clang::FileID id) {
      if (auto entry = sm_.getFileEntryRefForID(id))
        text += "@" + absoluteFileName(sm_, entry->getName());
    };
    add(file);
    // Each TU has its own copy of a static function a header defines, and
    // macros can make them differ. A type is the same in all of them.
    if (file != sm_.getMainFileID() && !llvm::isa<clang::TypeDecl>(decl) &&
        !field)
      add(sm_.getMainFileID());
  }
  it->second = llvm::StringRef(text).copy(text_);
  return it->second;
}

std::string FactNames::at(clang::SourceLocation loc) const {
  const clang::SourceLocation expansion = sm_.getExpansionLoc(loc);
  auto entry = sm_.getFileEntryRefForID(sm_.getFileID(expansion));
  if (!entry)
    return "<unknown>:0:0";
  return absoluteFileName(sm_, entry->getName()) + ":" +
         std::to_string(sm_.getExpansionLineNumber(expansion)) + ":" +
         std::to_string(sm_.getExpansionColumnNumber(expansion));
}

namespace {

using InitializerFn = llvm::function_ref<void(const clang::NamedDecl *,
                                              const clang::Expr *)>;

class BodyFinder : public clang::RecursiveASTVisitor<BodyFinder> {
public:
  BodyFinder(const clang::SourceManager &sm,
             llvm::function_ref<void(const clang::FunctionDecl *)> fn,
             InitializerFn init)
      : sm_(sm), fn_(fn), init_(init) {}
  bool shouldVisitTemplateInstantiations() const { return true; }

  // A subtree of a system header holds no body of the program's own,
  // except the instantiations of a template declared there, which are not
  // the program's code either.
  bool TraverseDecl(clang::Decl *decl) {
    if (decl && !llvm::isa<clang::TranslationUnitDecl>(decl) &&
        !llvm::isa<clang::NamespaceDecl, clang::LinkageSpecDecl>(decl) &&
        decl->getLocation().isValid() &&
        sm_.isInSystemHeader(sm_.getExpansionLoc(decl->getLocation())))
      return true;
    return clang::RecursiveASTVisitor<BodyFinder>::TraverseDecl(decl);
  }

  bool VisitFunctionDecl(clang::FunctionDecl *decl) {
    if (fn_ && decl->doesThisDeclarationHaveABody() &&
        !decl->isDependentContext())
      fn_(decl);
    return true;
  }
  bool VisitVarDecl(clang::VarDecl *decl) {
    if (decl->isFileVarDecl() && decl->hasInit())
      initializer(decl, decl->getInit());
    return true;
  }
  bool VisitFieldDecl(clang::FieldDecl *decl) {
    if (decl->hasInClassInitializer())
      initializer(decl, decl->getInClassInitializer());
    return true;
  }
  bool VisitParmVarDecl(clang::ParmVarDecl *decl) {
    const auto *fn = llvm::dyn_cast<clang::FunctionDecl>(decl->getDeclContext());
    if (fn && decl->hasDefaultArg() && !decl->hasUnparsedDefaultArg() &&
        !decl->hasUninstantiatedDefaultArg())
      initializer(fn, decl->getDefaultArg());
    return true;
  }
  bool VisitLambdaExpr(clang::LambdaExpr *lambda) {
    const clang::CXXMethodDecl *op = lambda->getCallOperator();
    if (!op)
      return true;
    if (const auto *generic = op->getDescribedFunctionTemplate()) {
      for (const clang::FunctionDecl *made : generic->specializations())
        if (!made->isDependentContext() && made->isThisDeclarationADefinition())
          TraverseDecl(const_cast<clang::FunctionDecl *>(made));
    } else if (fn_ && op->hasBody() && !op->isDependentContext()) {
      fn_(op);
    }
    return true;
  }

private:
  void initializer(const clang::NamedDecl *at, const clang::Expr *init) {
    if (init_ && init && !at->getDeclContext()->isDependentContext() &&
        !init->isTypeDependent() && !init->isValueDependent() &&
        seen_.insert(init).second) // a redeclaration inherits its default
      init_(at, init);
  }

  const clang::SourceManager &sm_;
  llvm::function_ref<void(const clang::FunctionDecl *)> fn_;
  InitializerFn init_;
  llvm::DenseSet<const clang::Expr *> seen_;
};

} // namespace

void forEachFunctionBody(
    clang::ASTContext &context,
    llvm::function_ref<void(const clang::FunctionDecl *)> fn) {
  BodyFinder(context.getSourceManager(), fn, nullptr)
      .TraverseDecl(context.getTranslationUnitDecl());
}

void forEachInitializer(clang::ASTContext &context, InitializerFn fn) {
  BodyFinder(context.getSourceManager(), nullptr, fn)
      .TraverseDecl(context.getTranslationUnitDecl());
}

bool isStableScope(const clang::FunctionDecl *fn) {
  if (fn->getParentFunctionOrMethod())
    return false;
  const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(fn);
  return !method || !method->getParent()->isLambda();
}

std::string reportScope(const clang::Decl *decl) {
  const auto usrOf = [](const clang::NamedDecl *named) -> std::string {
    llvm::SmallString<128> usr;
    if (!clang::index::generateUSRForDecl(named, usr))
      return std::string(usr);
    return named->getQualifiedNameAsString();
  };
  const auto *self = llvm::dyn_cast<clang::FunctionDecl>(decl);
  if (self ? isStableScope(self) : !decl->getParentFunctionOrMethod())
    if (const auto *named = llvm::dyn_cast<clang::NamedDecl>(decl))
      return usrOf(named);
  for (const clang::DeclContext *dc = decl->getParentFunctionOrMethod(); dc;
       dc = llvm::cast<clang::Decl>(dc)->getParentFunctionOrMethod()) {
    const auto *fn = llvm::dyn_cast<clang::FunctionDecl>(dc);
    if (!fn)
      break; // a block or captured statement
    if (isStableScope(fn))
      return usrOf(fn);
  }
  return "";
}

// What `if constexpr` leaves out.
static const clang::Stmt *discardedBranch(const clang::Stmt *stmt) {
  const auto *branch = llvm::dyn_cast<clang::IfStmt>(stmt);
  if (!branch || !branch->isConstexpr())
    return nullptr;
  const auto *value = llvm::dyn_cast<clang::ConstantExpr>(branch->getCond());
  if (!value || !value->hasAPValueResult() ||
      !value->getAPValueResult().isInt())
    return nullptr;
  return value->getAPValueResult().getInt().getBoolValue() ? branch->getElse()
                                                          : branch->getThen();
}

void forEachStmt(const clang::Stmt *root,
                 llvm::function_ref<void(const clang::Stmt *)> fn) {
  if (!root)
    return;
  // An explicit stack: generated code nests deeper than a thread's stack.
  llvm::SmallVector<const clang::Stmt *, 32> stack{root};
  llvm::SmallVector<const clang::Stmt *, 16> children;
  while (!stack.empty()) {
    const clang::Stmt *stmt = stack.pop_back_val();
    if (llvm::isa<clang::UnaryExprOrTypeTraitExpr, clang::CXXNoexceptExpr>(
            stmt))
      continue;
    fn(stmt);
    children.clear();
    if (const auto *lambda = llvm::dyn_cast<clang::LambdaExpr>(stmt)) {
      for (const clang::Expr *init : lambda->capture_inits())
        if (init)
          children.push_back(init);
    } else if (const auto *pick =
                   llvm::dyn_cast<clang::GenericSelectionExpr>(stmt);
               pick && !pick->isResultDependent()) {
      children.push_back(pick->getResultExpr());
    } else if (const auto *pick = llvm::dyn_cast<clang::ChooseExpr>(stmt);
               pick && !pick->isConditionDependent()) {
      children.push_back(pick->getChosenSubExpr());
    } else if (const clang::Stmt *dropped = discardedBranch(stmt)) {
      for (const clang::Stmt *child : stmt->children())
        if (child && child != dropped)
          children.push_back(child);
    } else {
      for (const clang::Stmt *child : stmt->children())
        if (child)
          children.push_back(child);
    }
    stack.append(children.rbegin(), children.rend());
  }
}

void forEachStmt(const clang::FunctionDecl *function,
                 llvm::function_ref<void(const clang::Stmt *)> fn) {
  if (const auto *ctor = llvm::dyn_cast<clang::CXXConstructorDecl>(function))
    for (const clang::CXXCtorInitializer *init : ctor->inits())
      forEachStmt(init->getInit(), fn);
  forEachStmt(function->getBody(), fn);
}

const clang::FunctionDecl *calleeOf(const clang::CallExpr *call) {
  if (const clang::FunctionDecl *callee = call->getDirectCallee())
    return callee;
  const clang::Expr *expr = call->getCallee()->IgnoreParenImpCasts();
  while (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(expr)) {
    if (op->getOpcode() != clang::BO_Comma)
      return nullptr;
    expr = op->getRHS()->IgnoreParenImpCasts();
  }
  const auto *ref = llvm::dyn_cast<clang::DeclRefExpr>(expr);
  return ref ? llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl()) : nullptr;
}

llvm::ArrayRef<const clang::Expr *>
argumentsOf(const clang::CallExpr *call, const clang::FunctionDecl *callee) {
  llvm::ArrayRef<const clang::Expr *> args(call->getArgs(),
                                           call->getNumArgs());
  const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(callee);
  if (method && !method->isExplicitObjectMemberFunction() &&
      llvm::isa<clang::CXXOperatorCallExpr>(call) && !args.empty())
    return args.drop_front();
  return args;
}

static bool isWritableReference(clang::QualType type) {
  return type->isReferenceType() &&
         !type.getNonReferenceType().isConstQualified();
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

void
forEachWrite(const clang::Stmt *stmt,
             llvm::function_ref<void(const clang::Expr *target,
                                     const clang::Expr *assigned)>
                 fn) {
  if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt)) {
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

const clang::VarDecl *variableIn(const clang::Expr *expr) {
  const auto *ref =
      llvm::dyn_cast<clang::DeclRefExpr>(expr->IgnoreParenCasts());
  return ref ? llvm::dyn_cast<clang::VarDecl>(ref->getDecl()) : nullptr;
}

const clang::Expr *stripCasts(const clang::Expr *expr) {
  while (expr) {
    const clang::Expr *next = expr->IgnoreParenCasts();
    if (const auto *full = llvm::dyn_cast<clang::FullExpr>(next))
      next = full->getSubExpr();
    else if (const auto *temp =
                 llvm::dyn_cast<clang::MaterializeTemporaryExpr>(next))
      next = temp->getSubExpr();
    else if (const auto *arg = llvm::dyn_cast<clang::CXXDefaultArgExpr>(next))
      next = arg->getExpr();
    else if (const auto *block = llvm::dyn_cast<clang::StmtExpr>(next)) {
      // ({ ...; value; })
      const clang::CompoundStmt *body = block->getSubStmt();
      if (const auto *last = llvm::dyn_cast_or_null<clang::Expr>(
              body->body_empty() ? nullptr : body->body_back()))
        next = last;
    }
    if (next == expr)
      return expr;
    expr = next;
  }
  return expr;
}

bool isDispatched(const clang::CallExpr *call) {
  const auto *method =
      llvm::dyn_cast_or_null<clang::CXXMethodDecl>(calleeOf(call));
  if (!method || !method->isVirtual() ||
      method->hasAttr<clang::FinalAttr>() ||
      method->getParent()->hasAttr<clang::FinalAttr>())
    return false;
  const auto *member =
      llvm::dyn_cast<clang::MemberExpr>(call->getCallee()->IgnoreParenCasts());
  return !member || !member->hasQualifier(); // x.Base::f() names one function
}

bool isExit(const clang::Stmt *stmt) {
  if (const auto *call = llvm::dyn_cast<clang::CallExpr>(stmt)) {
    const clang::FunctionDecl *callee = calleeOf(call);
    return callee && callee->isNoReturn();
  }
  return llvm::isa<clang::ReturnStmt, clang::GotoStmt, clang::IndirectGotoStmt,
                   clang::BreakStmt, clang::ContinueStmt, clang::CXXThrowExpr>(
      stmt);
}

void Conditions::clear() {
  branch_.clear();
  why_.clear();
  tests_.clear();
}

void Conditions::survey(const clang::Stmt *stmt) {
  const clang::Stmt *outer = branch_.lookup(stmt);
  if (outer)
    for (const clang::Stmt *child : stmt->children())
      if (child)
        branch_[child] = outer;
  const auto under = [&](const clang::Stmt *branch,
                         const clang::Expr *condition) {
    if (!branch)
      return;
    branch_[branch] = branch;
    why_[branch] = {condition, outer};
  };
  const clang::Expr *condition = nullptr;
  if (const auto *test = llvm::dyn_cast<clang::IfStmt>(stmt)) {
    condition = test->getCond();
    under(test->getThen(), condition);
    under(test->getElse(), condition);
  } else if (const auto *cases = llvm::dyn_cast<clang::SwitchStmt>(stmt)) {
    condition = cases->getCond();
    under(cases->getBody(), condition);
  } else if (const auto *loop = llvm::dyn_cast<clang::WhileStmt>(stmt)) {
    under(loop->getBody(), loop->getCond());
  } else if (const auto *loop = llvm::dyn_cast<clang::ForStmt>(stmt)) {
    under(loop->getBody(), loop->getCond());
  } else if (const auto *loop = llvm::dyn_cast<clang::CXXForRangeStmt>(stmt)) {
    under(loop->getBody(), nullptr);
  } else if (const auto *handler = llvm::dyn_cast<clang::CXXCatchStmt>(stmt)) {
    under(handler->getHandlerBlock(), nullptr);
  } else if (const auto *pick =
                 llvm::dyn_cast<clang::AbstractConditionalOperator>(stmt)) {
    under(pick->getTrueExpr(), pick->getCond());
    under(pick->getFalseExpr(), pick->getCond());
  } else if (const auto *op = llvm::dyn_cast<clang::BinaryOperator>(stmt);
             op && op->isLogicalOp()) {
    under(op->getRHS(), op->getLHS());
  }
  if (!condition)
    return;
  bool leaves = false;
  forEachStmt(stmt, [&](const clang::Stmt *inner) {
    leaves = leaves || isExit(inner);
  });
  if (leaves)
    tests_.emplace_back(condition, stmt->getBeginLoc());
}

void Conditions::around(
    const clang::Stmt *stmt,
    llvm::function_ref<void(const clang::Expr *)> visit) const {
  const clang::Stmt *branch = branch_.lookup(stmt);
  while (branch) {
    const auto &[condition, outer] = why_.find(branch)->second;
    visit(condition);
    branch = outer;
  }
}

} // namespace vycor

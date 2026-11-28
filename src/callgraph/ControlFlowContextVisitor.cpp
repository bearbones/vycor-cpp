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

#include "vycor/callgraph/BuildStats.h"
#include "vycor/callgraph/CallGraphBuilder.h"
#include "vycor/callgraph/CollapseFilter.h"
#include "vycor/callgraph/ControlFlowIndex.h"
#include "vycor/callgraph/CallGraph.h"
#include "vycor/callgraph/CrashGuard.h"
#include "vycor/callgraph/LockFacts.h"
#include "vycor/callgraph/ReferenceVisitor.h"
#include "vycor/callgraph/RetainUntilExit.h"
#include "vycor/callgraph/StaticInit.h"
#include "vycor/callgraph/UsrIdent.h"
#include "vycor/compat/CallLoc.h"
#include "vycor/compat/ClangVersion.h"
#include "vycor/compat/PchCache.h"
#include "vycor/compat/ToolAdjusters.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Support/raw_ostream.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

namespace {
std::atomic<unsigned> g_cfCrashCount{0};

// One TU parse under the in-process crash guard (callgraph/CrashGuard.h).
// Returns ClangTool::run's status, or -1 when the parse crashed (signal in
// *crashSignal).
int runCfToolGuarded(const clang::tooling::CompilationDatabase &compDb,
                     const std::string &file,
                     clang::tooling::FrontendActionFactory &factory,
                     const vycor::PchCache *pchCache,
                     const std::string &sysroot = "",
                     int *crashSignal = nullptr) {
  int status = -1;
  int sig = 0;
  if (!vycor::runCrashGuarded(
          [&] {
            auto tool = vycor::makeClangTool(compDb, {file}, pchCache, sysroot);
            status = tool.run(&factory);
          },
          &sig)) {
    g_cfCrashCount.fetch_add(1, std::memory_order_relaxed);
    llvm::errs() << "CRASH (signal " << sig << ") in CF index for " << file
                 << " — skipping\n";
    if (crashSignal)
      *crashSignal = sig;
    return -1;
  }
  return status;
}

// TUs whose parse reported at least one error, per bake. Surfaced loudly at
// the end of bakeIndexes: a hollow index built from failed parses looks
// superficially plausible (headers index partially before the fatal error),
// so a silent stderr scroll-past is not enough.
std::atomic<unsigned> g_cfParseErrorCount{0};

// Sink for per-TU outcomes across a parallel bake (BakedIndexes::outcomes).
struct OutcomeSink {
  vycor::TuOutcomes *outcomes = nullptr;
  std::mutex mutex;
};

// ClangTool::run's status: 0 clean, 1 the parse reported errors (the AST
// was still walked, so the TU's facts are partial), 2 a file had no
// compile command; -1 is the crash guard's.
vycor::TuOutcome outcomeFor(int status, int crashSignal) {
  switch (status) {
  case 0:
    return {vycor::TuStatus::Indexed, ""};
  case 1:
    return {vycor::TuStatus::Partial, "parse errors"};
  case 2:
    return {vycor::TuStatus::Skipped, "no compile command"};
  default:
    return {vycor::TuStatus::Crashed,
            "signal " + std::to_string(crashSignal)};
  }
}

// Run one guarded parse (`parse` returns the run status, -1 = crashed with
// the signal in its argument), timing it and recording the outcome.
// `stats` may be null (timing skipped); the parse-error counter always
// advances. `preTu`, when set, fires before the parse (worker-mode
// WORKER-TU marker). `outcomeSink`, when set, receives the TU's TuOutcome.
void bakeRun(const std::string &file,
             const std::function<int(int *crashSignal)> &parse, int phase,
             vycor::BuildStats *stats,
             const std::function<void(const std::string &)> &preTu,
             OutcomeSink *outcomeSink = nullptr) {
  if (preTu)
    preTu(file);
  auto t0 = std::chrono::steady_clock::now();
  int crashSignal = 0;
  int status = parse(&crashSignal);
  if (status == 1)
    g_cfParseErrorCount.fetch_add(1, std::memory_order_relaxed);
  if (outcomeSink && outcomeSink->outcomes) {
    std::lock_guard<std::mutex> lock(outcomeSink->mutex);
    (*outcomeSink->outcomes)[file] = outcomeFor(status, crashSignal);
  }
  if (stats) {
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
    stats->addTuStat({file, phase, ms, status});
  }
}
} // anonymous namespace

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Basic/ExceptionSpecificationType.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Lex/Lexer.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "clang/Tooling/Tooling.h"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace vycor {

// ============================================================================
// Helpers (same pattern as CallGraphBuilder.cpp)
// ============================================================================

static std::string formatLocationHelper(clang::SourceManager &sm,
                                        clang::SourceLocation loc) {
  auto sLoc = sm.getSpellingLoc(loc);
  llvm::SmallString<128> buf;
  llvm::raw_svector_ostream os(buf);
  os << sm.getFilename(sLoc) << ':' << sm.getSpellingLineNumber(sLoc) << ':'
     << sm.getSpellingColumnNumber(sLoc);
  return std::string(buf.str());
}

// Set of qualified lock type names recognized out of the box. Matched by
// the stripped leading "::" of the record's qualified name.
static const std::unordered_set<std::string> &builtinLockTypes() {
  static const std::unordered_set<std::string> k = {
      "std::lock_guard",    "std::unique_lock",
      "std::shared_lock",   "std::scoped_lock",
      "absl::MutexLock",    "absl::ReaderMutexLock",
      "absl::WriterMutexLock",
  };
  return k;
}

// Classify a type as an RAII local we want to track. Returns nullopt if
// the type is trivially destructed or not a class. Returns Lock when the
// type is a recognized lock; SmartPtr for std::unique_ptr/shared_ptr;
// Other for any remaining non-trivial-destructor class.
std::optional<RaiiKind> classifyRaiiType(clang::QualType qt,
                                         const LockTypeConfig &cfg) {
  if (qt.isNull())
    return std::nullopt;
  auto canonical = qt.getCanonicalType();
  auto *rd = canonical->getAsCXXRecordDecl();
  if (!rd || !rd->hasDefinition())
    return std::nullopt;

  std::string qname = rd->getQualifiedNameAsString();

  // (a) Built-in lock allowlist.
  if (cfg.useBuiltins) {
    const auto &builtins = builtinLockTypes();
    if (builtins.count(qname))
      return RaiiKind::Lock;
  }
  // (b) User-supplied allowlist.
  for (const auto &allowed : cfg.userAllowlist) {
    if (qname == allowed)
      return RaiiKind::Lock;
  }
  // (c) Clang thread-safety attributes on the record.
  if (rd->hasAttr<clang::CapabilityAttr>() ||
      rd->hasAttr<clang::ScopedLockableAttr>())
    return RaiiKind::Lock;

  // (d) Smart pointers.
  if (qname == "std::unique_ptr" || qname == "std::shared_ptr")
    return RaiiKind::SmartPtr;

  // (e) Any other non-trivial destructor → Other.
  auto *dtor = rd->getDestructor();
  if (dtor && !dtor->isTrivial())
    return RaiiKind::Other;

  return std::nullopt;
}

// ============================================================================
// ControlFlowContextVisitor (Phase 3)
// ============================================================================

class ControlFlowContextVisitor
    : public clang::RecursiveASTVisitor<ControlFlowContextVisitor> {
public:
  ControlFlowContextVisitor(ControlFlowIndex &index, const CallGraph &graph,
                            clang::SourceManager &sm,
                            const std::string &tuPath = "",
                            std::shared_ptr<UsrCache> usrs =
                                std::make_shared<UsrCache>())
      : index_(index), graph_(graph), sm_(sm), tuPath_(tuPath),
        usrs_(std::move(usrs)) {}

  void setASTContext(clang::ASTContext *ctx) { ctx_ = ctx; }
  void setCollapseFilter(const CollapseFilter *filter) { collapse_ = filter; }
  void setLockConfig(const LockTypeConfig *cfg) { lockCfg_ = cfg; }
  void setChannelConfig(const ChannelTypeConfig *cfg, ChannelIndex *index) {
    channelConfig_ = cfg;
    channelIndex_ = index;
  }

  // -- Function traversal (push/pop funcStack_) ----------------------------

  bool TraverseFunctionDecl(clang::FunctionDecl *decl) {
    funcStack_.push_back(decl);
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseFunctionDecl(decl);
    assertionGuards_.resize(savedAssertions);
    funcStack_.pop_back();
    return result;
  }

  bool TraverseCXXMethodDecl(clang::CXXMethodDecl *decl) {
    funcStack_.push_back(decl);
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseCXXMethodDecl(decl);
    assertionGuards_.resize(savedAssertions);
    funcStack_.pop_back();
    return result;
  }

  bool TraverseCXXConstructorDecl(clang::CXXConstructorDecl *decl) {
    funcStack_.push_back(decl);
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseCXXConstructorDecl(decl);
    assertionGuards_.resize(savedAssertions);
    funcStack_.pop_back();
    return result;
  }

  bool TraverseCXXDestructorDecl(clang::CXXDestructorDecl *decl) {
    funcStack_.push_back(decl);
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseCXXDestructorDecl(decl);
    assertionGuards_.resize(savedAssertions);
    funcStack_.pop_back();
    return result;
  }

  bool TraverseCXXConversionDecl(clang::CXXConversionDecl *decl) {
    funcStack_.push_back(decl);
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseCXXConversionDecl(decl);
    assertionGuards_.resize(savedAssertions);
    funcStack_.pop_back();
    return result;
  }

  // A capture's initializer runs where the closure is created, in the
  // enclosing function and its context, as the edge builder records it:
  // the captures are read before the body's context replaces it.
  bool TraverseLambdaCapture(clang::LambdaExpr *expr,
                             const clang::LambdaCapture *capture,
                             clang::Expr *init) {
    if (expr == capturesRead_)
      return true;
    return RecursiveASTVisitor::TraverseLambdaCapture(expr, capture, init);
  }

  bool TraverseLambdaExpr(clang::LambdaExpr *expr) {
    for (unsigned i = 0, n = expr->capture_size(); i != n; ++i) {
      const clang::LambdaCapture *capture = expr->capture_begin() + i;
      if (capture->isExplicit() || shouldVisitImplicitCode())
        if (!RecursiveASTVisitor::TraverseLambdaCapture(
                expr, capture, expr->capture_init_begin()[i]))
          return false;
    }
    clang::LambdaExpr *const savedCaptures = capturesRead_;
    capturesRead_ = expr;
    auto *op = expr->getCallOperator();
    if (op)
      funcStack_.push_back(op);
    std::vector<std::vector<RaiiLocal>> savedScopes;
    std::vector<TryScopeEntry> savedTries;
    std::vector<GuardEntry> savedGuards;
    std::vector<GuardEntry> savedAssertions;
    const bool savedInsideCatch = insideCatchBlock_;
    savedScopes.swap(scopeStack_);
    savedTries.swap(tryScopeStack_);
    savedGuards.swap(guardStack_);
    savedAssertions.swap(assertionGuards_);
    insideCatchBlock_ = false;
    bool result = RecursiveASTVisitor::TraverseLambdaExpr(expr);
    scopeStack_.swap(savedScopes);
    tryScopeStack_.swap(savedTries);
    guardStack_.swap(savedGuards);
    assertionGuards_.swap(savedAssertions);
    insideCatchBlock_ = savedInsideCatch;
    if (op)
      funcStack_.pop_back();
    capturesRead_ = savedCaptures;
    return result;
  }

  // -- Try/catch traversal (push/pop tryScopeStack_) -----------------------

  bool TraverseCXXTryStmt(clang::CXXTryStmt *stmt) {
    TryScopeEntry entry;
    entry.tryLocation = formatLocation(stmt->getTryLoc());
    entry.enclosingFunction = getCurrentFunction().display;
    entry.depth = tryScopeStack_.size();

    for (unsigned i = 0; i < stmt->getNumHandlers(); ++i) {
      entry.handlers.push_back(
          analyzeCatchClause(stmt->getHandler(i)));
    }

    tryScopeStack_.push_back(std::move(entry));

    // Traverse the try body — calls here see the enclosing try scope.
    TraverseStmt(stmt->getTryBlock());
    tryScopeStack_.pop_back();

    // A handler body runs after its try block has been unwound: an
    // exception thrown (or rethrown) inside it is caught only by the
    // scopes ENCLOSING this try, never by this try's own handlers. So the
    // handler bodies are traversed with the scope popped; insideCatchBlock
    // marks the contexts they produce. The flag is restored, not cleared,
    // so a try nested inside a handler keeps the outer handler's marking.
    const bool wasInsideCatch = insideCatchBlock_;
    for (unsigned i = 0; i < stmt->getNumHandlers(); ++i) {
      insideCatchBlock_ = true;
      TraverseStmt(stmt->getHandler(i)->getHandlerBlock());
    }
    insideCatchBlock_ = wasInsideCatch;
    return true; // Skip base traversal — we manually traversed children.
  }

  // Whether a statement subtree contains a bare `throw;`. Conservative: a
  // rethrow anywhere in the handler (a nested try, a branch, a lambda
  // defined there) counts, because the question the oracle asks is
  // whether the caught exception MAY continue outward.
  static bool containsRethrow(const clang::Stmt *stmt) {
    if (!stmt)
      return false;
    if (const auto *throwExpr = llvm::dyn_cast<clang::CXXThrowExpr>(stmt)) {
      if (!throwExpr->getSubExpr())
        return true;
    }
    for (const clang::Stmt *child : stmt->children()) {
      if (containsRethrow(child))
        return true;
    }
    return false;
  }

  // -- Compound-statement scopes (push/pop scopeStack_) --------------------

  bool TraverseCompoundStmt(clang::CompoundStmt *stmt) {
    scopeStack_.push_back({});
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseCompoundStmt(stmt);
    assertionGuards_.resize(savedAssertions);
    scopeStack_.pop_back();
    return result;
  }

  bool TraverseWhileStmt(clang::WhileStmt *stmt) {
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseWhileStmt(stmt);
    assertionGuards_.resize(savedAssertions);
    return result;
  }

  bool TraverseDoStmt(clang::DoStmt *stmt) {
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseDoStmt(stmt);
    assertionGuards_.resize(savedAssertions);
    return result;
  }

  bool TraverseForStmt(clang::ForStmt *stmt) {
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseForStmt(stmt);
    assertionGuards_.resize(savedAssertions);
    return result;
  }

  bool TraverseCXXForRangeStmt(clang::CXXForRangeStmt *stmt) {
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseCXXForRangeStmt(stmt);
    assertionGuards_.resize(savedAssertions);
    return result;
  }

  bool TraverseSwitchStmt(clang::SwitchStmt *stmt) {
    const size_t savedAssertions = assertionGuards_.size();
    bool result = RecursiveASTVisitor::TraverseSwitchStmt(stmt);
    assertionGuards_.resize(savedAssertions);
    return result;
  }

  // Track local RAII VarDecls as they appear in lexical scope. Calls that
  // follow in the same CompoundStmt see the local as live.
  bool VisitVarDecl(clang::VarDecl *decl) {
    if (scopeStack_.empty())
      return true;
    // An init-capture is a member of the closure, not a local of the
    // function that creates it.
    if (!decl->isLocalVarDecl() || decl->isInitCapture())
      return true;
    LockTypeConfig emptyCfg;
    const auto &cfg = lockCfg_ ? *lockCfg_ : emptyCfg;
    auto kind = classifyRaiiType(decl->getType(), cfg);
    if (!kind)
      return true;

    RaiiLocal local;
    local.typeName = decl->getType().getCanonicalType().getAsString();
    local.varName = decl->getNameAsString();
    local.declLocation = formatLocation(decl->getLocation());
    local.kind = *kind;
    scopeStack_.back().push_back(std::move(local));
    return true;
  }

  // -- If-statement traversal (push/pop guardStack_) -----------------------

  bool TraverseIfStmt(clang::IfStmt *stmt) {
    GuardEntry guard;
    guard.conditionText = getSourceText(stmt->getCond());
    guard.location = formatLocation(stmt->getIfLoc());

    // The init statement, the condition variable, and the condition run
    // unguarded: calls there get the enclosing context, not the guard.
    // (They used to be skipped entirely, leaving `if (f())` without a
    // call-site context.)
    if (stmt->getInit())
      TraverseStmt(stmt->getInit());
    if (auto *condVar = stmt->getConditionVariableDeclStmt())
      TraverseStmt(condVar);
    if (stmt->getCond())
      TraverseStmt(stmt->getCond());

    // Traverse the then-branch with guard context.
    guard.inTrueBranch = true;
    guardStack_.push_back(guard);
    const size_t savedThenAssertions = assertionGuards_.size();
    if (stmt->getThen())
      TraverseStmt(stmt->getThen());
    assertionGuards_.resize(savedThenAssertions);
    guardStack_.pop_back();

    // Traverse the else-branch with negated guard context.
    if (stmt->getElse()) {
      guard.inTrueBranch = false;
      guardStack_.push_back(guard);
      const size_t savedElseAssertions = assertionGuards_.size();
      TraverseStmt(stmt->getElse());
      assertionGuards_.resize(savedElseAssertions);
      guardStack_.pop_back();
    }

    return true; // Skip base — manually traversed.
  }

  // -- Visit call sites and snapshot context -------------------------------

  bool VisitCallExpr(clang::CallExpr *expr) {
    Ident caller = getCurrentFunction();
    if (caller.display.empty())
      return true;

    if (!isInUserCode(callBeginLoc(expr)))
      return true;

    if (auto *memberCall = llvm::dyn_cast<clang::CXXMemberCallExpr>(expr))
      maybeRecordChannelSite(memberCall, caller);

    Ident calleeId;
    if (auto *callee = expr->getDirectCallee()) {
      calleeId = usrs_->identFor(callee);
      // Skip internal edges within collapsed paths.
      if (!funcStack_.empty() &&
          isCollapsedEdge(funcStack_.back()->getLocation(),
                          callee->getLocation()))
        return true;
    } else {
      // Indirect call — record with placeholder name (synth identity: no
      // decl backs it).
      calleeId.display = "<indirect>";
      calleeId.usr = "vycor-synth:<indirect>";
    }

    // Check if this is an assertion macro (assert, DCHECK, etc.).
    if (isAssertionCall(calleeId.display)) {
      // Record the assertion as a guard for subsequent calls in scope.
      // We handle this by checking the callee name — the assertion's
      // condition is the first argument.
      if (expr->getNumArgs() > 0) {
        GuardEntry guard;
        guard.conditionText = getSourceText(expr->getArg(0));
        guard.location = formatLocation(callBeginLoc(expr));
        guard.inTrueBranch = true;
        guard.isAssertion = true;
        // Assertions don't create a scope — they guard everything after
        // them in the current block. We record them as guards at this
        // call site for context, but don't push to the stack.
        // For now, just add the assertion context to subsequent calls
        // by storing it as a "point guard".
        assertionGuards_.push_back(guard);
      }
      return true;
    }

    CallSiteContext ctx = buildContext(caller, calleeId,
                                       callBeginLoc(expr));
    index_.addCallSiteContext(std::move(ctx));
    return true;
  }

  bool VisitCXXConstructExpr(clang::CXXConstructExpr *expr) {
    Ident caller = getCurrentFunction();
    if (caller.display.empty())
      return true;

    if (!isInUserCode(expr->getBeginLoc()))
      return true;

    auto *ctor = expr->getConstructor();
    if (!ctor || ctor->isImplicit())
      return true;

    // Skip internal edges within collapsed paths.
    if (!funcStack_.empty() &&
        isCollapsedEdge(funcStack_.back()->getLocation(), ctor->getLocation()))
      return true;

    CallSiteContext ctx = buildContext(caller, usrs_->identFor(ctor),
                                       expr->getBeginLoc());
    index_.addCallSiteContext(std::move(ctx));
    return true;
  }

  // The site of the edge CallGraphEdgeVisitor::addAllocationEdge records
  // for a new- or delete-expression, under the same conditions, so a path
  // that ends at `operator new` has the try scopes around the expression.
  bool VisitCXXNewExpr(clang::CXXNewExpr *expr) {
    recordAllocationSite(expr->getOperatorNew(), expr->getBeginLoc());
    return true;
  }

  bool VisitCXXDeleteExpr(clang::CXXDeleteExpr *expr) {
    recordAllocationSite(expr->getOperatorDelete(), expr->getBeginLoc());
    return true;
  }

  // The site of the edge CallGraphEdgeVisitor::VisitCXXThrowExpr records,
  // under the same conditions: a path that ends at the throw has the try
  // scopes around the expression.
  bool VisitCXXThrowExpr(clang::CXXThrowExpr *expr) {
    Ident caller = getCurrentFunction();
    if (caller.display.empty() || !isInUserCode(expr->getThrowLoc()))
      return true;
    index_.addCallSiteContext(
        buildContext(caller, throwCalleeIdent(expr->getSubExpr() == nullptr),
                     expr->getThrowLoc()));
    return true;
  }

private:
  void recordAllocationSite(const clang::FunctionDecl *fn,
                            clang::SourceLocation loc) {
    if (!fn)
      return; // unresolved: the type or the operand is dependent
    Ident caller = getCurrentFunction();
    if (caller.display.empty())
      return;
    if (!isInUserCode(loc))
      return;
    if (!funcStack_.empty() &&
        isCollapsedEdge(funcStack_.back()->getLocation(), fn->getLocation()))
      return;
    index_.addCallSiteContext(buildContext(caller, usrs_->identFor(fn), loc));
  }

  ControlFlowIndex &index_;
  // Not read by this visitor today; kept so the constructor matches the
  // other per-TU visitors. [[maybe_unused]] for clang -Wunused-private-field.
  [[maybe_unused]] const CallGraph &graph_;
  clang::SourceManager &sm_;
  std::string tuPath_;
  clang::ASTContext *ctx_ = nullptr;
  const CollapseFilter *collapse_ = nullptr;
  const LockTypeConfig *lockCfg_ = nullptr;
  const ChannelTypeConfig *channelConfig_ = nullptr;
  ChannelIndex *channelIndex_ = nullptr;

  std::vector<clang::FunctionDecl *> funcStack_;
  // The lambda whose captures TraverseLambdaExpr has read already.
  clang::LambdaExpr *capturesRead_ = nullptr;
  // Per-scope stack of RAII locals declared inside the current lexical
  // CompoundStmt. Outer scope at the front, innermost scope at the back.
  std::vector<std::vector<RaiiLocal>> scopeStack_;

  struct TryScopeEntry {
    std::string tryLocation;
    std::string enclosingFunction;
    std::vector<CatchHandlerInfo> handlers;
    unsigned depth = 0;
  };
  std::vector<TryScopeEntry> tryScopeStack_;

  struct GuardEntry {
    std::string conditionText;
    std::string location;
    bool inTrueBranch = true;
    bool isAssertion = false;
  };
  std::vector<GuardEntry> guardStack_;
  std::vector<GuardEntry> assertionGuards_;

  bool insideCatchBlock_ = false;

  std::shared_ptr<UsrCache> usrs_;

  Ident getCurrentFunction() const {
    if (funcStack_.empty())
      return {};
    auto *top = funcStack_.back();
    if (auto *md = llvm::dyn_cast<clang::CXXMethodDecl>(top)) {
      if (md->getParent() && md->getParent()->isLambda()) {
        std::string enclosing;
        for (auto it = funcStack_.rbegin() + 1; it != funcStack_.rend(); ++it) {
          auto *fd = *it;
          if (auto *mm = llvm::dyn_cast<clang::CXXMethodDecl>(fd)) {
            if (mm->getParent() && mm->getParent()->isLambda())
              continue;
          }
          enclosing = fd->getQualifiedNameAsString();
          break;
        }
        std::string site =
            formatLocationHelper(sm_, md->getParent()->getBeginLoc());
        std::string parent =
            enclosing.empty() ? std::string("<tu>") : enclosing;
        std::string name = "lambda#" + site + "#" + parent;
        Ident id;
        id.usr = "vycor-lambda:" + name;
        id.display = std::move(name);
        return id;
      }
    }
    return usrs_->identFor(top);
  }

  std::string formatLocation(clang::SourceLocation loc) const {
    return formatLocationHelper(sm_, loc);
  }

  bool isInUserCode(clang::SourceLocation loc) const {
    if (loc.isInvalid())
      return false;
    return !sm_.isInSystemHeader(sm_.getSpellingLoc(loc));
  }

  bool isCollapsedEdge(clang::SourceLocation callerLoc,
                       clang::SourceLocation calleeLoc) const {
    if (!collapse_ || collapse_->empty())
      return false;
    auto callerFile = sm_.getFilename(sm_.getSpellingLoc(callerLoc));
    auto calleeFile = sm_.getFilename(sm_.getSpellingLoc(calleeLoc));
    return collapse_->isCollapsed(callerFile) &&
           collapse_->isCollapsed(calleeFile);
  }

  CatchHandlerInfo analyzeCatchClause(clang::CXXCatchStmt *catchStmt) {
    CatchHandlerInfo info;
    auto caughtType = catchStmt->getCaughtType();
    if (caughtType.isNull()) {
      info.isCatchAll = true;
    } else {
      info.caughtType = caughtType.getAsString();
    }
    info.location = formatLocation(catchStmt->getCatchLoc());
    info.bodySummary = extractHandlerBodySummary(catchStmt);
    info.rethrows = containsRethrow(catchStmt->getHandlerBlock());
    return info;
  }

  // Best-effort source-text summary of a catch handler body. Returns an
  // empty string for macro-expanded or otherwise unprintable bodies.
  std::string
  extractHandlerBodySummary(clang::CXXCatchStmt *catchStmt) const {
    if (!ctx_)
      return "";
    auto *body = catchStmt->getHandlerBlock();
    if (!body)
      return "";
    auto range = clang::CharSourceRange::getTokenRange(body->getSourceRange());
    auto text = clang::Lexer::getSourceText(range, sm_, ctx_->getLangOpts());
    std::string s(text);
    // Truncate to min(160 chars, 3 newlines).
    constexpr size_t kMaxChars = 160;
    constexpr unsigned kMaxNewlines = 3;
    unsigned nl = 0;
    size_t cut = s.size();
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '\n') {
        ++nl;
        if (nl >= kMaxNewlines) {
          cut = i;
          break;
        }
      }
      if (i + 1 >= kMaxChars) {
        cut = i + 1;
        break;
      }
    }
    if (cut < s.size())
      s.resize(cut);
    return s;
  }

  NoexceptSpec extractNoexceptSpec(const clang::FunctionDecl *decl) const {
    auto *proto = decl->getType()->getAs<clang::FunctionProtoType>();
    if (!proto)
      return NoexceptSpec::None;

    switch (proto->getExceptionSpecType()) {
    case clang::EST_BasicNoexcept:
    case clang::EST_NoexceptTrue:
      return NoexceptSpec::Noexcept;
    case clang::EST_NoexceptFalse:
      return NoexceptSpec::NoexceptFalse;
    case clang::EST_DynamicNone:
      return NoexceptSpec::ThrowNone;
    case clang::EST_None:
    case clang::EST_Dynamic:
      return NoexceptSpec::None;
    default:
      return NoexceptSpec::Unknown;
    }
  }

  std::string getSourceText(const clang::Stmt *stmt) const {
    if (!stmt || !ctx_)
      return "";
    auto range = clang::CharSourceRange::getTokenRange(stmt->getSourceRange());
    auto text = clang::Lexer::getSourceText(range, sm_, ctx_->getLangOpts());
    // Truncate very long conditions for readability.
    std::string result(text);
    if (result.size() > 200)
      result = result.substr(0, 197) + "...";
    return result;
  }

  bool isAssertionCall(const std::string &name) const {
    // Match common assertion functions/macros.
    return name == "__assert_fail" || name == "__assert_rtn" ||
           name == "__assert" || name.find("DCHECK") != std::string::npos ||
           name.find("CHECK") != std::string::npos ||
           name.find("ASSERT") != std::string::npos;
  }

  // Innermost first: enclosing if/else guards, then in-scope assertions.
  // Shared by buildContext (CallSiteContext) and maybeRecordChannelSite
  // (ChannelSite) — both attach the same guard evidence to their call site.
  std::vector<ConditionalGuard> snapshotGuards() const {
    std::vector<ConditionalGuard> guards;
    for (auto it = guardStack_.rbegin(); it != guardStack_.rend(); ++it) {
      ConditionalGuard guard;
      guard.conditionText = it->conditionText;
      guard.location = it->location;
      guard.inTrueBranch = it->inTrueBranch;
      guard.isAssertion = it->isAssertion;
      guards.push_back(std::move(guard));
    }
    for (const auto &ag : assertionGuards_) {
      ConditionalGuard guard;
      guard.conditionText = ag.conditionText;
      guard.location = ag.location;
      guard.inTrueBranch = true;
      guard.isAssertion = true;
      guards.push_back(std::move(guard));
    }
    return guards;
  }

  // Resolve a channel call's receiver to the stable FieldDecl/VarDecl
  // backing it. Local variables and runtime-conditional receivers (e.g. a
  // pointer chosen via a ternary, or a strategy object picked once and
  // reused) are not resolved in V1 — the motivating use case (a guard-gated
  // call site, or two entirely distinct producer functions) doesn't need it;
  // see the design note in ChannelIndex.h.
  std::optional<Ident> resolveChannelDecl(clang::Expr *objExpr) const {
    objExpr = objExpr->IgnoreParenImpCasts();
    if (auto *me = llvm::dyn_cast<clang::MemberExpr>(objExpr)) {
      if (auto *field = llvm::dyn_cast<clang::FieldDecl>(me->getMemberDecl()))
        return usrs_->identFor(field);
      return std::nullopt;
    }
    if (auto *dre = llvm::dyn_cast<clang::DeclRefExpr>(objExpr)) {
      if (auto *var = llvm::dyn_cast<clang::VarDecl>(dre->getDecl()))
        return usrs_->identFor(var);
    }
    return std::nullopt;
  }

  // Detect a call to a registered channel type's produce/consume method and
  // record a ChannelSite. No-op when no ChannelTypeConfig is registered (the
  // opt-in default), so callers who don't use this feature pay nothing
  // beyond the isa<> check.
  void maybeRecordChannelSite(clang::CXXMemberCallExpr *memberCall,
                              const Ident &caller) {
    if (!channelConfig_ || !channelIndex_)
      return;
    auto *methodDecl = memberCall->getMethodDecl();
    if (!methodDecl)
      return;
    std::string methodName = methodDecl->getNameAsString();

    auto *objExpr = memberCall->getImplicitObjectArgument();
    if (!objExpr)
      return;
    clang::QualType objType = objExpr->IgnoreParenImpCasts()->getType();
    if (objType->isPointerType())
      objType = objType->getPointeeType();
    // SuppressTagKeyword: registered specs name types as "Queue", not
    // "struct Queue" — getAsString()'s default policy prints the elaborated
    // tag keyword, which would otherwise force every ChannelTypeSpec author
    // to know that Clang quirk.
    clang::PrintingPolicy policy(ctx_ ? ctx_->getLangOpts()
                                      : clang::LangOptions());
    policy.SuppressTagKeyword = true;
    std::string typeName =
        objType.getCanonicalType().getUnqualifiedType().getAsString(policy);

    for (const auto &spec : channelConfig_->registeredTypes) {
      if (spec.qualifiedTypeName != typeName)
        continue;
      bool isProduce = std::find(spec.produceMethods.begin(),
                                 spec.produceMethods.end(),
                                 methodName) != spec.produceMethods.end();
      bool isConsume =
          !isProduce &&
          std::find(spec.consumeMethods.begin(), spec.consumeMethods.end(),
                    methodName) != spec.consumeMethods.end();
      if (!isProduce && !isConsume)
        continue;

      auto channelIdent = resolveChannelDecl(objExpr);
      if (!channelIdent)
        return; // unresolvable receiver — see resolveChannelDecl's note

      ChannelSite site;
      site.channelId = channelIdent->usr;
      site.channelTypeName = spec.qualifiedTypeName;
      site.category = spec.category;
      site.op = isProduce ? ChannelOperation::Produce
                          : ChannelOperation::Consume;
      site.siteFunctionUsr = caller.usr;
      site.siteFunctionDisplay = caller.display;
      site.callSite = formatLocation(memberCall->getBeginLoc());
      site.enclosingGuards = snapshotGuards();
      site.tuPath = tuPath_;
      channelIndex_->addSite(std::move(site));
      return;
    }
  }

  CallSiteContext buildContext(const Ident &caller, const Ident &callee,
                               clang::SourceLocation callLoc) const {
    CallSiteContext ctx;
    ctx.callerName = caller.display;
    ctx.calleeName = callee.display;
    ctx.callerUsr = caller.usr;
    ctx.calleeUsr = callee.usr;
    ctx.callSite = formatLocation(callLoc);
    ctx.tuPath = tuPath_;
    ctx.insideCatchBlock = insideCatchBlock_;

    // Snapshot try/catch scopes (innermost first = reverse of stack).
    for (auto it = tryScopeStack_.rbegin(); it != tryScopeStack_.rend(); ++it) {
      TryCatchScope scope;
      scope.tryLocation = it->tryLocation;
      scope.enclosingFunction = it->enclosingFunction;
      scope.handlers = it->handlers;
      scope.nestingDepth = it->depth;
      ctx.enclosingTryCatches.push_back(std::move(scope));
    }

    ctx.enclosingGuards = snapshotGuards();

    // Extract noexcept spec of the caller.
    if (!funcStack_.empty()) {
      ctx.callerNoexcept = extractNoexceptSpec(funcStack_.back());
    }

    // Snapshot live RAII locals, outer scope first, innermost last.
    for (const auto &frame : scopeStack_) {
      for (const auto &local : frame)
        ctx.liveRaiiLocals.push_back(local);
    }

    return ctx;
  }
};

// ============================================================================
// Consumer / Action / Factory (standard chain)
// ============================================================================

namespace {

class ControlFlowContextConsumer : public clang::ASTConsumer {
public:
  ControlFlowContextConsumer(ControlFlowIndex &index, const CallGraph &graph,
                             clang::SourceManager &sm,
                             const CollapseFilter *collapse,
                             const LockTypeConfig *lockCfg,
                             const ChannelTypeConfig *channelCfg,
                             ChannelIndex *channelIndex,
                             const std::string &tuPath)
      : visitor_(index, graph, sm, tuPath) {
    visitor_.setCollapseFilter(collapse);
    visitor_.setLockConfig(lockCfg);
    visitor_.setChannelConfig(channelCfg, channelIndex);
  }

  void HandleTranslationUnit(clang::ASTContext &ctx) override {
    visitor_.setASTContext(&ctx);
    visitor_.TraverseDecl(ctx.getTranslationUnitDecl());
  }

private:
  ControlFlowContextVisitor visitor_;
};

class ControlFlowContextAction : public clang::ASTFrontendAction {
public:
  ControlFlowContextAction(ControlFlowIndex &index, const CallGraph &graph,
                            const CollapseFilter *collapse,
                            const LockTypeConfig *lockCfg,
                            const ChannelTypeConfig *channelCfg,
                            ChannelIndex *channelIndex,
                            const std::string &tuPath)
      : index_(index), graph_(graph), collapse_(collapse),
        lockCfg_(lockCfg), channelCfg_(channelCfg),
        channelIndex_(channelIndex), tuPath_(tuPath) {}

  std::unique_ptr<clang::ASTConsumer>
  CreateASTConsumer(clang::CompilerInstance &ci, llvm::StringRef) override {
    return std::make_unique<ControlFlowContextConsumer>(
        index_, graph_, ci.getSourceManager(), collapse_, lockCfg_,
        channelCfg_, channelIndex_, tuPath_);
  }

private:
  ControlFlowIndex &index_;
  const CallGraph &graph_;
  const CollapseFilter *collapse_;
  const LockTypeConfig *lockCfg_;
  const ChannelTypeConfig *channelCfg_;
  ChannelIndex *channelIndex_;
  std::string tuPath_;
};

class ControlFlowContextFactory
    : public clang::tooling::FrontendActionFactory {
public:
  ControlFlowContextFactory(ControlFlowIndex &index, const CallGraph &graph,
                             const CollapseFilter *collapse,
                             const LockTypeConfig *lockCfg,
                             const ChannelTypeConfig *channelCfg = nullptr,
                             ChannelIndex *channelIndex = nullptr,
                             const std::string &tuPath = "")
      : index_(index), graph_(graph), collapse_(collapse),
        lockCfg_(lockCfg), channelCfg_(channelCfg),
        channelIndex_(channelIndex), tuPath_(tuPath) {}

  std::unique_ptr<clang::FrontendAction> create() override {
    return std::make_unique<ControlFlowContextAction>(
        index_, graph_, collapse_, lockCfg_, channelCfg_, channelIndex_,
        tuPath_);
  }

private:
  ControlFlowIndex &index_;
  const CallGraph &graph_;
  const CollapseFilter *collapse_;
  const LockTypeConfig *lockCfg_;
  const ChannelTypeConfig *channelCfg_;
  ChannelIndex *channelIndex_;
  std::string tuPath_;
};

// CF-only counterpart of bakeTuLocally (below): parse into a local index,
// absorb it only after a clean return, leak a crashed one.
int indexCfLocally(ControlFlowIndex &index, ChannelIndex *channels,
                   const CallGraph &graph,
                   const clang::tooling::CompilationDatabase &compDb,
                   const std::string &file, const CollapseFilter *collapse,
                   const LockTypeConfig *lockCfg,
                   const ChannelTypeConfig *channelCfg,
                   const PchCache *pchCache, const std::string &sysroot) {
  struct Local {
    ControlFlowIndex index;
    ChannelIndex channels;
  };
  auto local = std::make_unique<Local>();
  ControlFlowContextFactory factory(local->index, graph, collapse, lockCfg,
                                    channelCfg,
                                    channels ? &local->channels : nullptr,
                                    file);
  int status = runCfToolGuarded(compDb, file, factory, pchCache, sysroot);
  if (status == -1) {
    retainUntilExit(local.release());
    return status;
  }
  index.absorb(local->index);
  if (channels)
    channels->absorb(local->channels);
  return status;
}

} // anonymous namespace

// ============================================================================
// Public API
// ============================================================================

ControlFlowIndex
buildControlFlowIndex(const clang::tooling::CompilationDatabase &compDb,
                      const std::vector<std::string> &files,
                      const CallGraph &graph,
                      const std::vector<std::string> &collapsePaths,
                      unsigned threadCount,
                      const PchCache *pchCache,
                      const std::string &sysroot,
                      const LockTypeConfig &lockCfg,
                      const ChannelTypeConfig &channelCfg,
                      ChannelIndex *channelsOut) {
  ControlFlowIndex index;
  CollapseFilter collapseFilter(collapsePaths);
  const CollapseFilter *collapsePtr =
      collapseFilter.empty() ? nullptr : &collapseFilter;
  const LockTypeConfig *lockCfgPtr = &lockCfg;
  const ChannelTypeConfig *channelCfgPtr = channelsOut ? &channelCfg : nullptr;

  CrashGuardScope crashGuard;
  g_cfCrashCount.store(0, std::memory_order_relaxed);

  bool parallel = threadCount != 1 && files.size() > 1;

  if (parallel) {
#if VYCOR_LLVM_AT_LEAST(19)
    llvm::DefaultThreadPool pool(
        llvm::hardware_concurrency(threadCount));
#else
    llvm::ThreadPool pool(
        llvm::hardware_concurrency(threadCount));
#endif
    for (const auto &file : files) {
      pool.async([&compDb, &index, &graph, collapsePtr, lockCfgPtr,
                  channelCfgPtr, channelsOut, pchCache, &sysroot, file]() {
        indexCfLocally(index, channelsOut, graph, compDb, file, collapsePtr,
                       lockCfgPtr, channelCfgPtr, pchCache, sysroot);
      });
    }
    pool.wait();
  } else {
    for (const auto &file : files)
      indexCfLocally(index, channelsOut, graph, compDb, file, collapsePtr,
                     lockCfgPtr, channelCfgPtr, pchCache, sysroot);
  }

  unsigned crashes = g_cfCrashCount.load(std::memory_order_relaxed);
  if (crashes > 0) {
    llvm::errs() << "cfindex: " << crashes << " TU(s) crashed and were skipped\n";
  }

  return index;
}

void indexTUControlFlow(ControlFlowIndex &index,
                        const clang::tooling::CompilationDatabase &compDb,
                        const std::string &file,
                        const CallGraph &graph,
                        const std::vector<std::string> &collapsePaths,
                        const PchCache *pchCache,
                        const std::string &sysroot,
                        const LockTypeConfig &lockCfg,
                        const ChannelTypeConfig &channelCfg,
                        ChannelIndex *channelsOut) {
  CollapseFilter collapseFilter(collapsePaths);
  const CollapseFilter *collapsePtr =
      collapseFilter.empty() ? nullptr : &collapseFilter;
  const ChannelTypeConfig *channelCfgPtr = channelsOut ? &channelCfg : nullptr;

  CrashGuardScope crashGuard;
  g_cfCrashCount.store(0, std::memory_order_relaxed);

  indexCfLocally(index, channelsOut, graph, compDb, file, collapsePtr,
                 &lockCfg, channelCfgPtr, pchCache, sysroot);

}

// ============================================================================
// Combined bake: Phase 1 parse, then Phase 2+3 on one shared parse per TU
// ============================================================================

namespace {

// All three phases — node/hierarchy index, edge building, and control-flow
// context extraction — over the same ASTContext: ONE frontend parse per TU.
// Safe because edge building has no cross-TU reads (the virtual-dispatch
// fan-out and the function-pointer-through-return join are both deferred to
// query time) and the CF visitor never reads the graph during traversal.
// The indexer runs first so same-TU state precedes the edge walk.
// Every file the frontend opened for this TU, with the stamp the
// FileManager recorded when it opened the file — whole-second mtime and
// size — and the TU itself left out. This is the warm start's
// dependency list. Each file is spelled by the real path the file
// system resolved when it was opened; the lexical spelling (absolute,
// dots removed — what TU stamps use) is the fallback, and is what
// identifies the TU. The two differ across symlinks: a `..` that climbs
// out of a symlinked directory lands somewhere else on disk than on
// paper (`/lib/gcc/<triple>/N/../..` is under `/usr` on a merged-/usr
// system), and a dependency recorded by the paper spelling names a file
// that is never there, so every warm start after it rebuilds cold.
std::vector<FileStamp> openedFiles(clang::SourceManager &sm,
                                   const std::string &tuPath) {
  std::vector<FileStamp> out;
  auto &fm = sm.getFileManager();
  for (auto it = sm.fileinfo_begin(), e = sm.fileinfo_end(); it != e; ++it) {
    clang::FileEntryRef entry = it->first;
    llvm::SmallString<256> path(entry.getName());
    fm.makeAbsolutePath(path);
    llvm::sys::path::remove_dots(path, /*remove_dot_dot=*/true);
    if (path == tuPath)
      continue;
    llvm::StringRef real = entry.getFileEntry().tryGetRealPathName();
    FileStamp fs;
    fs.path = real.empty() ? std::string(path) : std::string(real);
    fs.mtimeNs = static_cast<uint64_t>(entry.getModificationTime()) *
                 1000000000ull;
    fs.size = static_cast<uint64_t>(entry.getSize());
    out.push_back(std::move(fs));
  }
  std::sort(out.begin(), out.end(),
            [](const FileStamp &a, const FileStamp &b) {
              return a.path < b.path;
            });
  out.erase(std::unique(out.begin(), out.end(),
                        [](const FileStamp &a, const FileStamp &b) {
                          return a.path == b.path;
                        }),
            out.end());
  return out;
}

// Move `from`'s roots onto the end of `into`.
void appendStaticInits(StaticInitFacts &into, StaticInitFacts &from) {
  into.roots.insert(into.roots.end(),
                    std::make_move_iterator(from.roots.begin()),
                    std::make_move_iterator(from.roots.end()));
  into.collected = into.collected || from.collected;
  from.roots.clear();
}

// Sink for the per-TU side facts of a parallel bake: openedFiles (`deps`,
// null when the caller does not record dependencies) and the
// static-initialization roots (`staticInits`, null when not collected).
struct DependencySink {
  TuDependencies *deps = nullptr;
  StaticInitFacts *staticInits = nullptr;
  std::mutex mutex;
};

class BakeEdgeAndContextConsumer : public clang::ASTConsumer {
public:
  BakeEdgeAndContextConsumer(CallGraph &graph, ControlFlowIndex &index,
                             clang::SourceManager &sm,
                             const CollapseFilter *collapse,
                             const LockTypeConfig *lockCfg,
                             const ChannelTypeConfig *channelCfg,
                             ChannelIndex *channelIndex,
                             ReferenceIndex *references,
                             const std::string &tuPath,
                             DependencySink *depSink)
      : indexerVisitor_(graph, sm, tuPath, usrs_),
        edgeVisitor_(graph, sm, tuPath, usrs_),
        cfVisitor_(index, graph, sm, tuPath, usrs_), sm_(sm), tuPath_(tuPath),
        references_(references), lockCfg_(lockCfg), depSink_(depSink) {
    edgeVisitor_.setCollapseFilter(collapse);
    cfVisitor_.setCollapseFilter(collapse);
    cfVisitor_.setLockConfig(lockCfg);
    cfVisitor_.setChannelConfig(channelCfg, channelIndex);
  }

  void HandleTranslationUnit(clang::ASTContext &ctx) override {
    indexerVisitor_.setASTContext(&ctx);
    indexerVisitor_.TraverseDecl(ctx.getTranslationUnitDecl());
    edgeVisitor_.setASTContext(&ctx);
    edgeVisitor_.TraverseDecl(ctx.getTranslationUnitDecl());
    cfVisitor_.setASTContext(&ctx);
    cfVisitor_.TraverseDecl(ctx.getTranslationUnitDecl());
    // Fourth traversal of the same AST: symbol reference facts.
    if (references_)
      ReferenceVisitor(*references_, sm_, tuPath_, lockCfg_, usrs_).run(ctx);
    if (depSink_ && depSink_->deps) {
      auto opened = openedFiles(sm_, tuPath_);
      std::lock_guard<std::mutex> lock(depSink_->mutex);
      (*depSink_->deps)[tuPath_] = std::move(opened);
    }
    if (depSink_ && depSink_->staticInits) {
      StaticInitFacts found;
      collectStaticInits(ctx, tuPath_, found);
      std::lock_guard<std::mutex> lock(depSink_->mutex);
      appendStaticInits(*depSink_->staticInits, found);
    }
  }

private:
  std::shared_ptr<UsrCache> usrs_ = std::make_shared<UsrCache>();
  CallGraphIndexerVisitor indexerVisitor_;
  CallGraphEdgeVisitor edgeVisitor_;
  ControlFlowContextVisitor cfVisitor_;
  clang::SourceManager &sm_;
  std::string tuPath_;
  ReferenceIndex *references_; // null: reference facts are not recorded
  const LockTypeConfig *lockCfg_; // null: the built-in lock types only
  DependencySink *depSink_;
};

class BakeEdgeAndContextAction : public clang::ASTFrontendAction {
public:
  BakeEdgeAndContextAction(CallGraph &graph, ControlFlowIndex &index,
                           const CollapseFilter *collapse,
                           const LockTypeConfig *lockCfg,
                           const ChannelTypeConfig *channelCfg,
                           ChannelIndex *channelIndex,
                           ReferenceIndex *references,
                           const std::string &tuPath,
                           DependencySink *depSink)
      : graph_(graph), index_(index), collapse_(collapse), lockCfg_(lockCfg),
        channelCfg_(channelCfg), channelIndex_(channelIndex),
        references_(references), tuPath_(tuPath), depSink_(depSink) {}

  std::unique_ptr<clang::ASTConsumer>
  CreateASTConsumer(clang::CompilerInstance &ci, llvm::StringRef) override {
    return std::make_unique<BakeEdgeAndContextConsumer>(
        graph_, index_, ci.getSourceManager(), collapse_, lockCfg_,
        channelCfg_, channelIndex_, references_, tuPath_, depSink_);
  }

private:
  CallGraph &graph_;
  ControlFlowIndex &index_;
  const CollapseFilter *collapse_;
  const LockTypeConfig *lockCfg_;
  const ChannelTypeConfig *channelCfg_;
  ChannelIndex *channelIndex_;
  ReferenceIndex *references_;
  std::string tuPath_;
  DependencySink *depSink_;
};

class BakeEdgeAndContextFactory : public clang::tooling::FrontendActionFactory {
public:
  BakeEdgeAndContextFactory(CallGraph &graph, ControlFlowIndex &index,
                            const CollapseFilter *collapse,
                            const LockTypeConfig *lockCfg,
                            const ChannelTypeConfig *channelCfg,
                            ChannelIndex *channelIndex,
                            ReferenceIndex *references,
                            const std::string &tuPath,
                            DependencySink *depSink = nullptr)
      : graph_(graph), index_(index), collapse_(collapse), lockCfg_(lockCfg),
        channelCfg_(channelCfg), channelIndex_(channelIndex),
        references_(references), tuPath_(tuPath), depSink_(depSink) {}

  std::unique_ptr<clang::FrontendAction> create() override {
    return std::make_unique<BakeEdgeAndContextAction>(
        graph_, index_, collapse_, lockCfg_, channelCfg_, channelIndex_,
        references_, tuPath_, depSink_);
  }

private:
  CallGraph &graph_;
  ControlFlowIndex &index_;
  const CollapseFilter *collapse_;
  const LockTypeConfig *lockCfg_;
  const ChannelTypeConfig *channelCfg_;
  ChannelIndex *channelIndex_;
  ReferenceIndex *references_;
  std::string tuPath_;
  DependencySink *depSink_;
};

// Parse `file` into TU-local indexes under the crash guard and absorb them
// into the shared ones only after the parse returned. A crashed parse's
// local indexes may be torn (and a local lock held), so they are leaked,
// never merged or destroyed: the TU contributes no partial facts, and no
// lock the other threads use is ever held by a crashed thread.
int bakeTuLocally(CallGraph &graph, ControlFlowIndex &cfIndex,
                  ChannelIndex *channels, ReferenceIndex *references,
                  const clang::tooling::CompilationDatabase &compDb,
                  const std::string &file, const CollapseFilter *collapse,
                  const LockTypeConfig *lockCfg,
                  const ChannelTypeConfig *channelCfg,
                  const PchCache *pchCache, const std::string &sysroot,
                  DependencySink *depSink, int *crashSignal,
                  bool moveIntoEmpty = false) {
  auto local = std::make_unique<BakedIndexes>();
  DependencySink localDeps;
  localDeps.deps = &local->deps;
  if (depSink && depSink->staticInits)
    localDeps.staticInits = &local->staticInits;
  BakeEdgeAndContextFactory factory(local->graph, local->cfIndex, collapse,
                                    lockCfg, channelCfg,
                                    channels ? &local->channels : nullptr,
                                    references ? &local->references : nullptr,
                                    file, depSink ? &localDeps : nullptr);
  int status =
      runCfToolGuarded(compDb, file, factory, pchCache, sysroot, crashSignal);
  if (status == -1) {
    retainUntilExit(local.release()); // torn: see above
    return status;
  }
  if (moveIntoEmpty) {
    graph = std::move(local->graph);
    cfIndex = std::move(local->cfIndex);
    if (channels)
      *channels = std::move(local->channels);
    if (references)
      *references = std::move(local->references);
  } else {
    graph.absorb(local->graph);
    cfIndex.absorb(local->cfIndex);
    if (channels)
      channels->absorb(local->channels);
    if (references)
      references->absorb(local->references);
  }
  if (depSink && depSink->deps) {
    std::lock_guard<std::mutex> lock(depSink->mutex);
    for (auto &kv : local->deps)
      (*depSink->deps)[kv.first] = std::move(kv.second);
  }
  if (depSink && depSink->staticInits) {
    std::lock_guard<std::mutex> lock(depSink->mutex);
    appendStaticInits(*depSink->staticInits, local->staticInits);
  }
  return status;
}

} // anonymous namespace

BakedIndexes bakeIndexes(const clang::tooling::CompilationDatabase &compDb,
                         const std::vector<std::string> &files,
                         const std::vector<std::string> &collapsePaths,
                         unsigned threadCount,
                         const PchCache *pchCache,
                         const std::string &sysroot,
                         const LockTypeConfig &lockCfg,
                         BuildStats *stats,
                         std::function<void(const std::string &)> preTu,
                         const ChannelTypeConfig &channelCfg,
                         bool recordReferences) {
  BakedIndexes out;
  ReferenceIndex *const references =
      recordReferences ? &out.references : nullptr;
  CollapseFilter collapseFilter(collapsePaths);
  const CollapseFilter *collapsePtr =
      collapseFilter.empty() ? nullptr : &collapseFilter;
  const ChannelTypeConfig *channelCfgPtr =
      channelCfg.registeredTypes.empty() ? nullptr : &channelCfg;

  CrashGuardScope crashGuard;
  g_cfCrashCount.store(0, std::memory_order_relaxed);
  g_cfParseErrorCount.store(0, std::memory_order_relaxed);
  if (stats)
    stats->threads = threadCount;

  bool parallel = threadCount != 1 && files.size() > 1;
  auto bakeStart = std::chrono::steady_clock::now();
  DependencySink depSink;
  depSink.deps = &out.deps;
  depSink.staticInits = &out.staticInits;
  OutcomeSink outcomeSink;
  outcomeSink.outcomes = &out.outcomes;

  // Single pass: all three visitor phases share one frontend parse per TU
  // (no phase barrier — edge building has no cross-TU reads).
  if (parallel) {
#if VYCOR_LLVM_AT_LEAST(19)
    llvm::DefaultThreadPool pool(llvm::hardware_concurrency(threadCount));
#else
    llvm::ThreadPool pool(llvm::hardware_concurrency(threadCount));
#endif

    for (const auto &file : files) {
      pool.async([&compDb, &out, collapsePtr, &lockCfg, channelCfgPtr,
                  references, pchCache, &sysroot, stats, &preTu, &depSink,
                  &outcomeSink, file]() {
        bakeRun(
            file,
            [&](int *sig) {
              return bakeTuLocally(out.graph, out.cfIndex, &out.channels,
                                   references, compDb, file, collapsePtr,
                                   &lockCfg,
                                   channelCfgPtr, pchCache, sysroot, &depSink,
                                   sig);
            },
            0, stats, preTu, &outcomeSink);
      });
    }
    pool.wait();
  } else {
    bool firstClean = true;
    for (const auto &file : files) {
      bakeRun(
          file,
          [&](int *sig) {
            int st = bakeTuLocally(out.graph, out.cfIndex, &out.channels,
                                   references, compDb, file, collapsePtr,
                                   &lockCfg,
                                   channelCfgPtr, pchCache, sysroot, &depSink,
                                   sig, /*moveIntoEmpty=*/firstClean);
            if (st != -1)
              firstClean = false;
            return st;
          },
          0, stats, preTu, &outcomeSink);
    }
  }
  if (stats)
    stats->phase2WallMs = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - bakeStart)
                              .count();

  // TUs arrive in completion order; the canonical order does not depend
  // on it. Collected even when no TU had a root: "none" is a fact.
  out.staticInits.collected = true;
  out.staticInits.canonicalize();

  unsigned crashes = g_cfCrashCount.load(std::memory_order_relaxed);
  if (crashes > 0) {
    llvm::errs() << "bake: " << crashes << " TU parse(s) crashed and were "
                 << "skipped (" << files.size() << " TUs total)\n";
  }
  unsigned parseErrors = g_cfParseErrorCount.load(std::memory_order_relaxed);
  if (parseErrors > 0) {
    llvm::errs() << "bake: WARNING: " << parseErrors << " of "
                 << files.size() << " TU parse(s) reported errors — the "
                 << "index may be missing nodes/edges/contexts. Check include "
                 << "paths (--extra-arg can inject e.g. "
                 << "--gcc-install-dir=/usr/lib/gcc/<triple>/<ver>)\n";
  }

  return out;
}

BakedIndexes bakeParsedTU(clang::ASTContext &ctx, const std::string &tuPath,
                          const std::vector<std::string> &collapsePaths,
                          const LockTypeConfig &lockCfg,
                          const ChannelTypeConfig &channelCfg,
                          bool recordReferences) {
  BakedIndexes out;
  CollapseFilter collapseFilter(collapsePaths);
  const CollapseFilter *collapsePtr =
      collapseFilter.empty() ? nullptr : &collapseFilter;
  const ChannelTypeConfig *channelCfgPtr =
      channelCfg.registeredTypes.empty() ? nullptr : &channelCfg;
  DependencySink depSink;
  depSink.deps = &out.deps;

  BakeEdgeAndContextConsumer consumer(
      out.graph, out.cfIndex, ctx.getSourceManager(), collapsePtr, &lockCfg,
      channelCfgPtr, channelCfgPtr ? &out.channels : nullptr,
      recordReferences ? &out.references : nullptr, tuPath, &depSink);
  consumer.HandleTranslationUnit(ctx);

  if (ctx.getDiagnostics().hasErrorOccurred())
    out.outcomes[tuPath] = TuOutcome{TuStatus::Partial, "parse errors"};
  else
    out.outcomes[tuPath] = TuOutcome{TuStatus::Indexed, ""};
  return out;
}

} // namespace vycor

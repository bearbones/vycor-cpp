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

#pragma once

#include "vycor/check/GlobalIndex.h"
#include "vycor/check/TuProbe.h"
#include "vycor/callgraph/TuOutcome.h"

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Tooling/Tooling.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringSet.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace vycor {

class CallGraph;

// Runs one check worker over `batch` (the --isolate-workers seam, mirror
// of callgraph's WorkerRunner): phase is CheckCheckpoint::kPhaseIndex or
// kPhaseAnalyze; globalIndexPath is the merged-index handoff file for
// phase 2 (empty in phase 1); the worker writes its shard to shardPath and
// its stderr (WORKER-TU markers + diagnostics) to stderrPath. Any nonzero
// return triggers the crash/bisect protocol.
using CheckWorkerRunner = std::function<int(
    uint8_t phase, const std::string &globalIndexPath,
    const std::vector<std::string> &batch, const std::string &shardPath,
    const std::string &stderrPath)>;

// Options controlling the behaviour of the check analysis pipeline. Opt-in
// fields remain false by default so existing callers see no behaviour
// change. Passed by const-ref through runAnalysis into the AST visitors.
struct AnalysisOptions {
  // The core visibility checks (on by default, matching historical
  // behaviour; the --checks selection layer in the CLI maps named checks
  // onto these booleans — see check/CheckSet.h).
  bool enableAdlDiag = true;  // adl-visibility: ADL_* diagnostics
  bool enableCtadDiag = true; // ctad-visibility: CTAD_Fallback

  // specialization-visibility: a TU implicitly instantiates a primary
  // template while an explicit specialization exists in a header that TU
  // does not include — IFNDR ([temp.expl.spec]), silently mixed
  // instantiations at link time. On by default: it is the same
  // visibility-fragility family as ADL/CTAD and fires only on a proven
  // invisible specialization.
  bool enableSpecializationDiag = true;

  // static-init-order: a dynamic initializer directly reading another
  // TU's dynamically-initialized global (the classic static initialization
  // order fiasco, proven cross-TU rather than pattern-guessed). On by
  // default: index-only and fires only on a proven cross-TU edge.
  bool enableStaticInitOrderDiag = true;

  // default-arg-divergence: declaration sites that disagree on a
  // parameter's default argument (each TU silently calls with whichever
  // value its includes provided). On by default: it fires only on an
  // actual cross-site conflict, which is near-certainly a bug.
  bool enableDefaultArgDiag = true;

  // exception-spec-divergence: declaration sites that disagree on whether
  // a function can throw. On by default: an in-TU contradiction is a
  // compile error, so every finding is a real cross-TU (or cross-flag)
  // disagreement — IFNDR, with unwind assumptions forked per TU.
  bool enableExceptionSpecDiag = true;

  // header-static-duplication: a MUTABLE internal-linkage static defined
  // in a header and materialized by two or more TUs — per-TU forked
  // state. On by default: duplication is proven (TUs counted), and const
  // copies — the common benign case — are silent.
  bool enableHeaderStaticDiag = true;

  // exception-escape: noexcept functions that can transitively reach an
  // uncaught throw across TUs (std::terminate). Off by default: the
  // name-level call summaries it walks conflate overload sets and skip
  // virtual/function-pointer dispatch, so treat findings as leads.
  bool enableExceptionEscapeDiag = false;

  // Emit Coverage_* diagnostics from analyzeCoverageProperties.
  bool enableCoverageDiag = false;

  // Collect ODR definition-site hashes during phase 1 and emit ODR_*
  // diagnostics from analyzeOdrViolations: vague-linkage entities (inline
  // functions, in-class method bodies, class definitions) whose
  // definitions differ across sites or across TUs — the ODR-violation
  // class linkers silently merge instead of diagnosing.
  bool enableOdrDiag = false;
  // Opt-in physical record-layout comparison; requires fresh header/flag facts.
  bool enableAbiLayoutDiag = false;
  // isa-leak (check/IsaLeak.h): vague-linkage functions emitted under
  // different code-generation flags; isaLeakFacets picks what is compared
  // (IsaLeakFacet bits). Index-only, so the facets apply in the parent.
  bool enableIsaLeakDiag = false;
  unsigned isaLeakFacets = kIsaLeakDefaultFacets;
  // The enabled fact checks (check/FactCheck.h), by name.
  std::vector<std::string> factChecks;

  // Possible application callback invocation with a live nonrecursive mutex.
  bool enableCallbackUnderLockDiag = false;

  // noexcept-candidate and its two sub-kinds: functions proven unable to
  // let an exception out that are not declared noexcept. Any of the three
  // turns the phase-1 fact collection on; each selects what is reported.
  // Off by default: a list of opportunities, not defects.
  bool enableNoexceptCandidateDiag = false;        // non-virtual, non-move
  bool enableNoexceptCandidateMoveDiag = false;    // move ctor / assignment
  bool enableNoexceptCandidateVirtualDiag = false; // virtual functions
  bool enableNoexceptCandidates() const {
    return enableNoexceptCandidateDiag || enableNoexceptCandidateMoveDiag ||
           enableNoexceptCandidateVirtualDiag;
  }

  // exception-boundary-escape: exceptions that can reach a thread entry,
  // a callback handed to C, an extern "C" definition, or a frame compiled
  // without exceptions. Runs over the noexcept-candidate facts, so it
  // turns their collection on too. Off by default (noisy).
  bool enableExceptionBoundaryDiag = false;
  bool collectNoexceptFacts() const {
    return enableNoexceptCandidates() || enableExceptionBoundaryDiag;
  }

  // Emit ADL_SameScore diagnostics when an invisible candidate ties the
  // resolved overload on every argument position. Off by default because
  // it's a noisier signal than the Pareto-dominance cases.
  bool warnSameScore = false;

  // Use the indexed TypeRelationIndex (inheritance, converting ctors,
  // conversion operators) to decide whether an invisible overload is a
  // plausible candidate for a call. Off by default — the legacy
  // arithmetic-or-exact heuristic is retained when this is disabled.
  bool modelConvertibility = false;

  // Names of registered organization CheckSpec (ExtensionRegistry) to
  // skip. Populated from OrgConfig::disabledChecks by the CLI.
  std::vector<std::string> disabledChecks;

  // Worker-pool size for the per-TU phases, with bakeIndexes' semantics:
  // 0 = all hardware threads, 1 = serial. Defaults to serial so library
  // callers see no behaviour change; the CLI passes its --threads value
  // (default 0).
  unsigned threadCount = 1;

  // When non-empty, per-TU progress is journaled to this file and replayed
  // on the next run (see check/Checkpoint.h): a run killed partway
  // resumes where it left off, and TUs whose parse fatally died twice are
  // skipped with a warning instead of re-killing every resume.
  std::string checkpointPath;

  // Subprocess worker isolation (megascope --isolate-workers equivalent):
  // when set, the per-TU parses run in worker subprocesses dispatched
  // through this callback under the batching + crash/bisect protocol
  // (callgraph/WorkerPool.h) instead of on the in-process pool — a TU that
  // crashes its worker costs only that TU. The CLI installs a
  // self-spawning runner; tests install in-process fakes. Composes with
  // checkpointPath: shard results are journaled as they land.
  CheckWorkerRunner isolatedRunner;

  // Worker-process count for isolatedRunner dispatch. 0 falls back to
  // threadCount, and 0 again to hardware concurrency (megascope's
  // --workers semantics). Workers run their batch single-threaded so the
  // last WORKER-TU stderr marker is an exact poison identifier.
  unsigned workerCount = 0;

  // Root directory for making diagnostic paths repo-relative. When non-empty
  // and absolutePaths is false, paths inside diagnostics (callLocation, file,
  // missingHeader, and embedded paths in message) are relativized against
  // projectRoot.
  std::string projectRoot;

  // When true, emit full absolute paths in diagnostics and reports instead of
  // repo-relative paths.
  bool absolutePaths = false;

  // When true, exception-escape diagnostics include (file:line) call-site
  // locations along the call chain to the uncaught throw.
  bool includeCallSiteLocations = false;

  // Phase 2 parses only the TUs whose phase-1 probe (check/TuProbe.h)
  // shows the analyzer could report something; the rest are known to
  // produce no phase-2 diagnostic. False parses every TU a second time,
  // which gives the same result at the cost of the parses (the tests
  // compare the two).
  bool elideSecondParse = true;
};

using AnalyzerOptions = AnalysisOptions;

// AST visitor that performs shadow lookups at ADL call sites and CTAD usages.
class AnalyzerVisitor : public clang::RecursiveASTVisitor<AnalyzerVisitor> {
public:
  AnalyzerVisitor(const GlobalIndex &index, clang::SourceManager &sm,
                  std::vector<Diagnostic> &diagnostics,
                  AnalysisOptions opts = AnalysisOptions{});

  bool VisitCallExpr(clang::CallExpr *expr);
  bool VisitVarDecl(clang::VarDecl *decl);
  bool VisitClassTemplateDecl(clang::ClassTemplateDecl *decl);

  void setASTContext(clang::ASTContext *ctx) { astContext_ = ctx; }

  // Probe mode (check/TuProbe.h): each visit records in `probe` what it
  // would have asked the index and reports nothing. finishProbe closes the
  // probe after the traversal.
  void setProbe(TuProbe *probe) { probe_ = probe; }
  void finishProbe();

private:
  const GlobalIndex &index_;
  clang::SourceManager &sm_;
  std::vector<Diagnostic> &diagnostics_;
  AnalysisOptions opts_;
  clang::ASTContext *astContext_ = nullptr;

  // Set of header paths included in the current TU (populated lazily).
  mutable bool includedFilesPopulated_ = false;
  mutable std::set<std::string> includedFiles_;

  // (template|args|specHeader) triples already reported this TU — the same
  // class template is visited once per redeclaration.
  std::set<std::string> reportedSpecs_;

  // Probe mode: the sink, what it already holds, and the class templates
  // whose instantiations were listed.
  TuProbe *probe_ = nullptr;
  // Calls already recorded: by (callee, argument types) identity, the
  // bytes of the pointers, and by the recorded strings.
  llvm::StringSet<> probedCalls_;
  std::set<std::string> probeKeys_;
  llvm::SmallPtrSet<const clang::ClassTemplateDecl *, 32> probedTemplates_;

  void populateIncludedFiles() const;
  bool isFileIncluded(const std::string &path) const;
  std::string formatLocation(clang::SourceLocation loc) const;
  std::string getFilePath(clang::SourceLocation loc) const;
  std::string enclosingScope(const clang::Expr *expr) const;
  std::string enclosingScope(const clang::VarDecl *decl) const;
};

// Fill `probe` from a parsed TU: AnalyzerVisitor in probe mode over the
// whole TU, under the same options the phase-2 analyzer will run with. The
// phase-1 parse calls it after indexing
// (IndexerActionFactory::setAfterIndexing).
void collectTuProbe(clang::ASTContext &context, const AnalysisOptions &opts,
                    TuProbe &probe);

// The after-indexing hook for the phase-1 parses of one file
// (IndexerActionFactory::setAfterIndexing): fills `probe`, which must
// outlive the parses, from the parse. A file the compilation database
// compiles under several commands is parsed once per command, and the
// analyzer reports on each of those parses; one probe cannot stand for
// parses that may include different files, so from the second parse on
// the probe is left uncollected and the file is analyzed.
[[nodiscard]] std::function<void(clang::ASTContext &)>
probeCollector(const AnalysisOptions &opts, TuProbe &probe);

// Whether phase 2 parses every TU whatever its probe says: something reads
// the AST itself (callback-under-lock, a registered and enabled per-TU
// organization check), or elision is off. Such a run collects no probes;
// an uncollected probe always means a second parse, so a worker that
// collected none is still read correctly by a parent that elides.
[[nodiscard]] bool everyTuNeedsSecondParse(const AnalysisOptions &opts);

// ASTConsumer that drives the AnalyzerVisitor, then any organization
// CheckSpec registered with ExtensionRegistry (see vycor/ext/Extensions.h).
class AnalyzerConsumer : public clang::ASTConsumer {
public:
  AnalyzerConsumer(const GlobalIndex &index, clang::SourceManager &sm,
                   std::vector<Diagnostic> &diagnostics,
                   AnalysisOptions opts = AnalysisOptions{});
  void HandleTranslationUnit(clang::ASTContext &context) override;

private:
  AnalyzerVisitor visitor_;
  const GlobalIndex &index_;
  std::vector<Diagnostic> &diagnostics_;
  AnalysisOptions opts_;
};

// FrontendAction that creates an AnalyzerConsumer.
class AnalyzerAction : public clang::ASTFrontendAction {
public:
  AnalyzerAction(const GlobalIndex &index, std::vector<Diagnostic> &diags,
                 AnalysisOptions opts = AnalysisOptions{});
  std::unique_ptr<clang::ASTConsumer>
  CreateASTConsumer(clang::CompilerInstance &ci, llvm::StringRef file) override;

private:
  const GlobalIndex &index_;
  std::vector<Diagnostic> &diagnostics_;
  AnalysisOptions opts_;
};

// Factory for creating AnalyzerActions, for use with ClangTool.
class AnalyzerActionFactory : public clang::tooling::FrontendActionFactory {
public:
  AnalyzerActionFactory(const GlobalIndex &index,
                        std::vector<Diagnostic> &diags,
                        AnalysisOptions opts = AnalysisOptions{});
  std::unique_ptr<clang::FrontendAction> create() override;

private:
  const GlobalIndex &index_;
  std::vector<Diagnostic> &diagnostics_;
  AnalysisOptions opts_;
};

// Analyze coverage-relevant properties across classes in the index.
// Emits diagnostics for GVA linkage mismatches, discardable ODR, etc.
void analyzeCoverageProperties(const GlobalIndex &index,
                               std::vector<Diagnostic> &diagnostics);

// Compare ODR definition sites across the whole project (index-only, like
// analyzeCoverageProperties — no AST needed). Emits:
//  - ODR_DivergentDefinition: one definition site whose body hashes
//    differently across TUs (the definition depends on preprocessor state
//    that differs between compile commands);
//  - ODR_DuplicateDefinition: the same entity defined at multiple distinct
//    sites with differing content (two headers each define it — the linker
//    will keep one arbitrarily). Token-identical copies at different sites
//    are deliberately NOT flagged (vendored duplicates are benign and
//    common); method-level duplicates inside an already-flagged class are
//    suppressed as noise.
void analyzeOdrViolations(const GlobalIndex &index,
                          std::vector<Diagnostic> &diagnostics);

// Compare written-out default arguments across declaration sites
// (index-only, phase 1.5). Emits DefaultArg_Divergent when two sites
// spell DIFFERENT defaults for the same parameter of the same function.
// A site that omits a default where another writes one is NOT flagged
// (the omitting side fails to compile short calls — a visible failure —
// and the header-declares/cpp-adds-for-internal-use pattern is common
// and legal).
void analyzeDefaultArgDivergence(const GlobalIndex &index,
                                 std::vector<Diagnostic> &diagnostics);

// Static initialization order fiasco, cross-TU-proven (index-only, phase
// 1.5): a dynamic initializer directly references a global that is itself
// dynamically initialized in a DIFFERENT file — order between TUs is
// unspecified, so the reader may observe the zero/constant-initialized
// state. Constant/constinit targets are safe and not flagged.
void analyzeStaticInitOrder(const GlobalIndex &index,
                            std::vector<Diagnostic> &diagnostics);

// exception-escape (index-only, phase 1.5): BFS from every noexcept
// function through the name-level call summaries' UNGUARDED calls (calls
// inside a try are conservatively treated as handled) to a function whose
// body throws outside every try. clang-tidy's bugprone-exception-escape
// goes blind one call deep at the TU boundary; the summaries cross it.
void analyzeExceptionEscape(const GlobalIndex &index,
                            std::vector<Diagnostic> &diagnostics,
                            bool includeCallSiteLocations = false);

// exception-spec-divergence (index-only, phase 1.5): groups declaration
// sites by (function, spec-stripped signature) and flags groups whose
// RESOLVED specs disagree — either different sites (a shim header adding
// noexcept the real header doesn't have) or one site resolving both ways
// across TUs (noexcept(MACRO) under differing compile flags).
void analyzeExceptionSpecDivergence(const GlobalIndex &index,
                                    std::vector<Diagnostic> &diagnostics);

// header-static-duplication (index-only, phase 1.5): mutable
// header-defined statics whose recorded tuPaths prove >= 2 TUs own a
// private copy. Const/constexpr copies stay silent.
void analyzeHeaderStaticDuplication(const GlobalIndex &index,
                                    std::vector<Diagnostic> &diagnostics);

// static-init-hazards: walk the call graph from every static-init root
// (dynamic initializers via their directly-called functions; ELF
// constructor functions directly) looking for loader-hostile work:
// dlopen/dlsym/dlclose/dladdr, pthread_create/join, std::thread
// construction/join, std::async, std::call_once. Initializers run under
// the dynamic linker's global lock when the library is loaded via
// dlopen/System.loadLibrary, and whether a resulting deadlock fires can
// depend on link order. Requires a built CallGraph (the CLI builds one
// when the check is enabled, like dead-code); runAnalysis's optional
// indexOut parameter supplies the index.
void analyzeStaticInitHazards(const GlobalIndex &index,
                              const CallGraph &graph,
                              std::vector<Diagnostic> &diagnostics);

// How each requested TU's parses ended, in sourceFiles order. Filled by
// runAnalysis when the caller passes one: the worse of the TU's phase-1
// and phase-2 outcomes, or the phase-1 outcome alone for a TU phase 2 did
// not parse (TuStatus::Indexed = its parses were clean,
// Partial = a parse reported errors, Skipped = no compile command,
// Crashed = its in-process parse died kMaxAttempts times on record in the
// checkpoint, Poisoned/TimedOut = its isolated worker crashed / hung).
// Replayed checkpoint records and worker shards carry the outcome the
// original parse had, so every execution mode reports the same rows.
struct AnalysisReport {
  std::vector<std::pair<std::string, TuOutcome>> tus;
  // How many TUs this run parsed a second time for the per-TU analysis
  // (phase 2). The rest were cleared by their phase-1 probe
  // (check/TuProbe.h), replayed from the checkpoint, or poisoned.
  size_t secondParses = 0;
};

// The worse of two outcomes for one TU (Indexed < Partial < Skipped <
// Crashed/Poisoned/TimedOut); `a` wins ties.
const TuOutcome &worseOutcome(const TuOutcome &a, const TuOutcome &b);

// ClangTool::run's status as an outcome: 0 clean, 1 the parse reported
// errors, 2 no compile command.
TuOutcome outcomeForToolStatus(int status);

// One deterministic physical-layout witness per record / target ABI.
void analyzeAbiLayoutDivergence(const GlobalIndex &index,
                                std::vector<Diagnostic> &diagnostics);

// Which of the noexcept-candidate checks report (docs/checks/
// noexcept-candidate.md): the main one never reports a move operation or
// a virtual function, each of which has its own check.
struct NoexceptCandidateOptions {
  bool general = true;
  bool moves = false;
  bool virtuals = false;
  // Every TU of the run was indexed without an error. When false, a
  // definition in a TU that is missing could be the one a cross-TU call
  // reaches, so a proof that leaves the TU it was recorded in is withheld.
  bool coverageComplete = true;
};

// What the proof did with every function definition it had facts for.
// Counts are definition sites (a function defined at two places counts
// twice, as it is reported twice); each site lands in exactly one of the
// first five.
struct NoexceptCandidateStats {
  size_t declaredNothrow = 0; // already cannot throw: nothing to report
  size_t proven = 0;          // cannot throw, not declared so
  // Refuted by what its own TU saw: a throw, something not modeled, or a
  // call to a function that TU defines and that can throw (the collector
  // folds those into the caller).
  size_t refutedByBody = 0;
  // Refuted only through a call that leaves the TU: to a function another
  // TU defines and that may throw, or to one with no definition in the
  // index.
  size_t refutedByCallee = 0;
  // Not refuted, but the proof runs through a definition collected from a
  // TU that parsed with errors: withheld rather than reported.
  size_t withheldUnreliable = 0;
  // Proven and selected, but coverage is incomplete and the proof relies
  // on a callee defined in another TU: findings withheld.
  size_t withheldCoverage = 0;
  size_t reported = 0; // proven, reportable, and its check is selected
};

// noexcept-candidate (index-only, phase 1.5): the greatest fixed point of
// "nothing in the body throws past it, and every callee it can unwind
// through is declared non-throwing or is itself in the set" over the
// per-function facts, so a recursion cycle with no throwing exit is proven
// as a whole. A callee the index holds no definition of is unknown, never
// non-throwing. Diagnostics carry a rank: functions called from a
// non-throwing function first, then swap and move operations, then the
// rest by the number of indexed callers.
void analyzeNoexceptCandidates(const GlobalIndex &index,
                               const NoexceptCandidateOptions &options,
                               std::vector<Diagnostic> &diagnostics,
                               NoexceptCandidateStats *stats = nullptr);

// exception-boundary-escape (docs/checks/exception-boundary-escape.md).
struct ExceptionBoundaryOptions {
  // Every TU of the run was indexed without an error. When false, "no
  // escape found" for a boundary is not a proof, and a callee with no
  // indexed definition may be defined in a TU that is missing.
  bool coverageComplete = true;
};

// Boundary functions are counted once per (kind, function); each lands in
// exactly one of the witness classes or in `clean`.
struct ExceptionBoundaryStats {
  size_t boundaries = 0;
  size_t proven = 0;  // a project throw on a path with no try at all
  size_t library = 0; // only a standard library throw on such a path
  size_t typed = 0;   // only paths through a try with typed handlers
  size_t unknown = 0; // only an unresolved call or undefined callee
  size_t clean = 0;   // no path to anything that can throw
  // Callbacks handed to a C-linkage function that a C++ TU defines with
  // exceptions on: not a boundary (that function's own extern "C"
  // definition is).
  size_t cppReceivers = 0;
  size_t reported = 0;
};

// exception-boundary-escape (index-only, phase 1.5): for every place an
// exception must not arrive and that is not declared non-throwing (a
// thread's initial function, a function handed to C as a callback, an
// extern "C" definition, a frame compiled without exceptions), the
// shortest call path over the noexcept-candidate facts to what can throw,
// classed by how sure the witness is. Diagnostics carry a rank (proven
// witnesses first); only proven ones are warnings, the rest notes.
void analyzeExceptionBoundaries(const GlobalIndex &index,
                                const ExceptionBoundaryOptions &options,
                                std::vector<Diagnostic> &diagnostics,
                                ExceptionBoundaryStats *stats = nullptr);

// Run the full two-phase analysis: index all sources, then analyze for
// fragile ADL/CTAD resolution. Opts controls which diagnostic classes are
// emitted and whether the convertibility model is consulted.
// When indexOut is non-null it is used as THE index (phase 1 populates
// it, later phases read it), letting the caller keep the merged index
// alive for post-analysis passes that need more context than phase 1.5
// has — the CLI hands it to analyzeStaticInitHazards together with a call
// graph. Pass a fresh GlobalIndex. When reportOut is non-null it receives
// every TU's outcome (AnalysisReport above).
std::vector<Diagnostic>
runAnalysis(const clang::tooling::CompilationDatabase &compDb,
            const std::vector<std::string> &sourceFiles,
            const AnalysisOptions &opts, GlobalIndex *indexOut = nullptr,
            AnalysisReport *reportOut = nullptr);

// Legacy bool-shape overload preserved for callers that only want to toggle
// the coverage diagnostics. Delegates to the AnalysisOptions variant.
std::vector<Diagnostic>
runAnalysis(const clang::tooling::CompilationDatabase &compDb,
            const std::vector<std::string> &sourceFiles,
            bool enableCoverageDiag = false);

} // namespace vycor

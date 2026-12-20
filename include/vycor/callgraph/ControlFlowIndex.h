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

#include "vycor/callgraph/BuildStats.h"
#include "vycor/callgraph/CallGraph.h"
#include "vycor/callgraph/ChannelIndex.h"
#include "vycor/callgraph/ConditionalGuard.h"
#include "vycor/callgraph/FileStamp.h"
#include "vycor/callgraph/StaticInit.h"
#include "vycor/callgraph/ReferenceIndex.h"
#include "vycor/callgraph/TuOutcome.h"
#include "vycor/callgraph/StringInterner.h"

#include "llvm/ADT/STLFunctionalExtras.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace llvm {
class MemoryBuffer;
} // namespace llvm

namespace clang {
class ASTContext;
namespace tooling {
class CompilationDatabase;
} // namespace tooling
} // namespace clang

namespace vycor {

// ============================================================================
// RAII scope context
// ============================================================================

enum class RaiiKind : uint8_t {
  Lock,     // std::lock_guard, absl::MutexLock, or user-declared lock type
  SmartPtr, // std::unique_ptr, std::shared_ptr
  Other,    // Any other non-trivial-destructor local (file handles, guards)
};

// One RAII-capable local variable live at a call site. These are stored
// per CallSiteContext; innermost scopes come last in liveRaiiLocals.
struct RaiiLocal {
  std::string typeName;    // Canonical qualified type name
  std::string varName;     // Source variable name (may be "")
  std::string declLocation; // file:line:col of the VarDecl
  RaiiKind kind = RaiiKind::Other;
};

// User/CLI-configurable lock type recognition. useBuiltins enables the
// standard allowlist (std::lock_guard/unique_lock/shared_lock/scoped_lock,
// absl::MutexLock/ReaderMutexLock/WriterMutexLock). userAllowlist adds
// extra qualified type names matched exactly (e.g. "RBX::Arbiter").
struct LockTypeConfig {
  std::vector<std::string> userAllowlist;
  bool useBuiltins = true;
};

// ============================================================================
// Exception handling context
// ============================================================================

struct CatchHandlerInfo {
  std::string caughtType; // Qualified type name, or "" for catch(...)
  bool isCatchAll = false;
  std::string location; // file:line:col of the catch keyword
  // First min(160 chars, 3 lines) of the handler body source text. Empty
  // when the body is macro-expanded or the source range is invalid.
  std::string bodySummary;
  // The handler body contains a bare `throw;`: the caught exception may
  // continue to the enclosing scopes. A handler that throws a NEW object
  // is not a rethrow (the original exception is consumed).
  bool rethrows = false;
};

struct TryCatchScope {
  std::string tryLocation;       // file:line:col of the try keyword
  std::string enclosingFunction; // Qualified name of containing function
  std::vector<CatchHandlerInfo> handlers;
  unsigned nestingDepth = 0; // 0 = outermost try in function
};

enum class NoexceptSpec {
  None,          // No noexcept specifier
  Noexcept,      // noexcept or noexcept(true)
  NoexceptFalse, // noexcept(false)
  ThrowNone,     // throw() (C++98 dynamic exception spec)
  Unknown        // Dependent or unresolved
};

// ConditionalGuard now lives in its own header (ConditionalGuard.h) so
// ChannelIndex can share it without depending on the rest of this file.

// ============================================================================
// Per-call-site record
// ============================================================================

struct CallSiteContext {
  std::string callerName; // Display name; matches CallGraphEdge::callerName
  std::string calleeName; // Display name of what's being called
  std::string callSite;   // file:line:col (join key with CallGraphEdge)

  // Canonical identities (F8). Visitors fill these with USRs; hand-built
  // contexts may leave them empty, in which case addCallSiteContext falls
  // back to the display names. Materialized query results always carry both.
  std::string callerUsr;
  std::string calleeUsr;

  // TU that produced this context (the path passed to indexTUControlFlow /
  // buildControlFlowIndex). Used by removeTU: callSite alone is unreliable
  // because its file component is the compile-command spelling (often
  // relative), not the TU path the caller knows.
  std::string tuPath;

  // Try/catch scopes enclosing this call, innermost first.
  std::vector<TryCatchScope> enclosingTryCatches;

  // Conditional guards enclosing this call, innermost first.
  std::vector<ConditionalGuard> enclosingGuards;

  // Noexcept spec of the caller function.
  NoexceptSpec callerNoexcept = NoexceptSpec::None;

  // Whether inside a catch block body (re-throw context).
  bool insideCatchBlock = false;

  // RAII-capable locals live at this call site. Outer scopes come first;
  // innermost-declared locals come last. A local is considered "live" when
  // its declaration is lexically before the call site inside a still-open
  // CompoundStmt scope.
  std::vector<RaiiLocal> liveRaiiLocals;
};

// ============================================================================
// ControlFlowIndex — parallel index alongside CallGraph
// ============================================================================

class ControlFlowIndex {
public:
  ControlFlowIndex();
  ~ControlFlowIndex();
  ControlFlowIndex(ControlFlowIndex &&other) noexcept;
  ControlFlowIndex &operator=(ControlFlowIndex &&other) noexcept;
  ControlFlowIndex(const ControlFlowIndex &) = delete;
  ControlFlowIndex &operator=(const ControlFlowIndex &) = delete;

  void addCallSiteContext(CallSiteContext ctx);

  // Pre-size the site/caller/callee maps for a known bulk insert (snapshot
  // load): avoids repeated rehashing of multi-million-entry tables.
  void reserveContexts(size_t n);

  // Look up context at a specific call site (file:line:col). Contexts are
  // stored in a deduplicated internal form; queries materialize
  // CallSiteContext values on the fly. Several contexts can share one
  // spelling (macro expanded in different functions); this overload returns
  // the unique match, or the FIRST live one when several exist — use the
  // caller-qualified overload for a specific context.
  std::optional<CallSiteContext> contextAtSite(const std::string &callSite) const;

  // Precise compound-key lookup (F8 macro fix): the context at `callSite`
  // whose caller matches `callerUsrOrName` (accepted as usr or display).
  std::optional<CallSiteContext>
  contextAtSite(const std::string &callSite,
                const std::string &callerUsrOrName) const;

  // The context of one call-graph edge: among the contexts at `callSite`
  // whose caller is `callerUsr` (usr or display accepted), the one
  // recorded for `calleeUsr`, else the one with the smallest callee
  // identity (a virtual-dispatch expansion or a deferred function-return
  // join names the static target, so a callee mismatch is expected
  // there). nullopt when nothing is indexed at the site for that caller —
  // "missing context", which path consumers must not read as "no
  // try/catch".
  std::optional<CallSiteContext>
  contextForEdge(const std::string &callSite, const std::string &callerUsr,
                 const std::string &calleeUsr) const;

  // All live contexts sharing a spelling (macro expansion gives several
  // call sites one file:line:col). Mirrors contextAtSite; the
  // disambiguation contract (PR C) enumerates these so a client can pick a
  // caller and re-query through the precise overload. Insertion order;
  // callers needing determinism sort the result.
  std::vector<CallSiteContext>
  contextsAtSite(const std::string &callSite) const;

  // All contexts where calleeName is the target (usr or display accepted).
  std::vector<CallSiteContext>
  contextsForCallee(const std::string &calleeName) const;

  // All contexts where callerName is the source (usr or display accepted).
  std::vector<CallSiteContext>
  contextsForCaller(const std::string &callerName) const;

  // The exception specification recorded for a function (usr or display
  // accepted), taken from its first live call-site context; nullopt for a
  // function with no indexed call site (a leaf, or not indexed at all).
  std::optional<NoexceptSpec>
  callerNoexceptOf(const std::string &caller) const;

  // All call sites targeting calleeName that are inside a try/catch.
  std::vector<CallSiteContext>
  protectedCallsTo(const std::string &calleeName) const;

  // All call sites targeting calleeName that are NOT inside a try/catch.
  std::vector<CallSiteContext>
  unprotectedCallsTo(const std::string &calleeName) const;

  [[nodiscard]] size_t size() const noexcept { return liveCount_; }

  // Visit every live context, materialized one at a time: `megascope
  // dump` streams a multi-million-site index through this without ever
  // holding a second copy of it. Stored order: insertion order for a
  // bake, the file's order (by call-site id) for a loaded snapshot. The
  // callback must not call back into this index (mutex_ is held for the
  // whole walk).
  void forEachContext(
      llvm::function_ref<void(const CallSiteContext &)> fn) const;

  // All live contexts as one vector (forEachContext collected).
  std::vector<CallSiteContext> allContexts() const;

  // Merge another index into this one, id-remapped (the worker-shard merge
  // counterpart of CallGraph::absorb). The shard's strings are interned
  // here once; scope/guard/RAII set tables dedup through the existing key
  // maps (RAII ids are remapped before keying — that table's key is in id
  // space); live contexts append through insertStored. Locks this->mutex_
  // then shard.mutex_: the shard is logically immutable during absorb
  // (single-threaded parent), its mutex is held only to keep the
  // private-state-reads-hold-the-lock discipline.
  void absorb(const ControlFlowIndex &shard);

  // Remove all contexts contributed by the given TU. Matches on the
  // recorded tuPath; contexts without one (hand-built in tests, or from
  // pre-provenance snapshots) fall back to a callSite prefix match.
  // Returns the number of contexts removed.
  size_t removeTU(const std::string &tuPath);
  // The same for several TUs at once; each affected index vector is
  // scrubbed once for the whole set (mirrors CallGraph::removeTUs).
  size_t removeTUs(const std::vector<std::string> &tuPaths);

  // Compact the contexts vector, eliminating tombstones. The shared set
  // tables are index-stable and left untouched.
  void compact();

  using SId = StringInterner::Id;

  // "no tuPath recorded" sentinel (the interner never assigns UINT32_MAX).
  static constexpr SId kNoString = UINT32_MAX;

  // The string behind an interned id (a ContextRecord field or a stored
  // RAII local), in either form of the index; "" for an id it does not
  // hold.
  std::string stringOf(SId id) const;

  // A read-only index whose contexts stay in the snapshot file
  // (format v12 loaded with LoadMode::ReadOnly): the load decodes the
  // set tables and nothing per context; every query reads the records
  // it needs through the mapping. Answers are identical to the resident
  // form's — tests/test_mapped_control_flow.cpp checks each query both
  // ways. Mutation is a contract violation (asserted, ignored in
  // release). docs/control-flow-access.md.
  bool isMapped() const { return mapped_ != nullptr; }

  // A context's shape: everything but who calls whom, where. Equal shapes
  // mean equal enclosing try/catch scopes, guards, live RAII locals,
  // caller noexcept spec, and catch-block flag.
  struct ContextShape {
    uint32_t scopeSet;
    uint32_t guardSet;
    uint32_t raiiSet;
    NoexceptSpec callerNoexcept;
    bool insideCatchBlock;
    bool operator<(const ContextShape &o) const;
  };

  // One live context by interned id (resolve through interner(); tuPath
  // is kNoString when none was recorded) plus its shape. A whole-index
  // pass walks these instead of materializing millions of contexts, and
  // materializes each distinct shape once through contextOfShape() —
  // the semantic diff's context signatures (impact/SemanticDiff.cpp).
  // Stored order (as forEachContext); the callback must not call back
  // into this index — resolve shapes through contextOfShape after the
  // walk.
  struct ContextRecord {
    SId callSite;
    SId callerUsr;
    SId callerName;
    SId calleeUsr;
    SId tuPath;
    ContextShape shape;
  };
  void forEachContextRecord(
      llvm::function_ref<void(const ContextRecord &)> fn) const;

  // A CallSiteContext carrying the shape's fields only (the identity
  // strings stay empty).
  CallSiteContext contextOfShape(const ContextShape &shape) const;

private:
  friend class SnapshotIO;
  friend class MegascopeBridge;

  // Interned form of RaiiLocal: three ids into interner_ plus the kind.
  struct StoredRaiiLocal {
    SId typeName;
    SId varName;
    SId declLocation;
    RaiiKind kind;
  };

  // Deduplicated per-context record. The public CallSiteContext costs
  // ~660 B/context on large testbeds (string/vector headers + heap blocks);
  // this form is a few dozen bytes, with the string payload interned and
  // the scope/guard/RAII vectors shared through the set tables below.
  struct StoredContext {
    SId caller;          // usr id (F8 identity key)
    SId callee;          // usr id
    SId callerDisplay;   // display-name id (== caller for name-only inserts)
    SId calleeDisplay;   // display-name id
    SId site;
    SId tuPath;          // kNoString when the context has no provenance
    uint32_t scopeSet;   // index into scopeSets_
    uint32_t guardSet;   // index into guardSets_
    uint32_t raiiSet;    // index into raiiSets_
    NoexceptSpec callerNoexcept;
    bool insideCatchBlock;
    bool live;           // false = tombstoned by removeTU
  };

  // Materialize the public value form of a stored context (resolve ids,
  // copy the shared set-table vectors).
  CallSiteContext materialize(const StoredContext &se) const;

  // Set-table dedup: convert an incoming vector to its table index, reusing
  // an existing entry when an identical set was seen before. Callers must
  // hold mutex_. An empty set always maps to index 0 (seeded at
  // construction), so "no try/catch" is exactly `scopeSet == 0`.
  // Set-table dedup. Callers hold mutex_ and pass the precomputed
  // canonical key (built OUTSIDE the lock — key construction is the
  // expensive part of an insert). Empty sets return index 0 (the seeded
  // empty entry) without touching the maps.
  static std::string scopeSetKey(const std::vector<TryCatchScope> &scopes);
  static std::string guardSetKey(const std::vector<ConditionalGuard> &guards);
  static std::string raiiSetKey(const std::vector<StoredRaiiLocal> &locals);
  uint32_t internScopeSet(std::string key, std::vector<TryCatchScope> scopes);
  uint32_t internGuardSet(std::string key,
                          std::vector<ConditionalGuard> guards);
  uint32_t internRaiiSet(std::string key,
                         std::vector<StoredRaiiLocal> locals);

  // Core insert shared by addCallSiteContext and snapshot load; callers
  // must hold mutex_ and pass already-interned ids / set indices.
  // trackTu=false skips the per-TU provenance (byTu_/noProvenance_) that
  // only removeTU/compact read — a read-only snapshot load.
  void insertStored(SId caller, SId callee, SId callerDisplay,
                    SId calleeDisplay, SId site, SId tuPath,
                    uint32_t scopeSet, uint32_t guardSet, uint32_t raiiSet,
                    NoexceptSpec callerNoexcept, bool insideCatchBlock,
                    bool trackTu = true);

  // The queries below run over positions — contexts_ indices for the
  // resident form, record positions for the mapped one — so each is
  // written once. storedAt decodes a mapped record (live = false when
  // it fails validation) or copies the resident one.
  StoredContext storedAt(size_t pos) const;
  std::optional<SId> findId(const std::string &s) const;
  // The contexts sharing a spelling, in stored order.
  std::vector<size_t> sitePositions(const std::string &callSite) const;
  // usr lookup with display fallback: by-name queries accept either
  // form; the usr key wins when both exist (they coincide for name-only
  // inserts). Empty when the name matches neither.
  enum class Side { Caller, Callee };
  std::vector<size_t> namePositions(Side side, const std::string &name) const;

  // The mapped form (see isMapped). Filled by SnapshotIO::load through
  // attachMapped, which parses the record region of a v12 control-flow
  // section — the records sorted by call site followed by the lookup
  // arrays — at `p` (advanced past it; false when the region is short).
  // `strings` is the section's interner table body (`stringCount`
  // length-prefixed entries in id order, `stringBytes` long); `buffer`
  // keeps the file mapped for the index's lifetime.
  struct MappedStore;
  static constexpr size_t kRecordBytes = 38;
  bool attachMapped(std::shared_ptr<llvm::MemoryBuffer> buffer,
                    const char *strings, size_t stringBytes,
                    uint32_t stringCount, const char *&p, const char *end);
  std::string_view mappedString(SId id) const;
  StoredContext mappedRecord(uint32_t pos) const;
  // Order indices [first, last) whose record field equals `id`; `order`
  // null means the records themselves (sorted by site).
  std::pair<uint32_t, uint32_t> mappedRange(const char *order, uint32_t count,
                                            size_t field, SId id) const;
  std::unique_ptr<MappedStore> mapped_;

  mutable std::mutex mutex_;
  StringInterner interner_;
  // deque, not vector: bulk growth without doubling-copy spikes; indices in
  // the maps below stay valid until compact() rewrites them.
  std::deque<StoredContext> contexts_;

  // Deduplicated set tables. Entry 0 of each is the empty set; entries are
  // append-only and index-stable (contexts reference them by index, and
  // compact() leaves them in place).
  std::deque<std::vector<TryCatchScope>> scopeSets_;
  std::deque<std::vector<ConditionalGuard>> guardSets_;
  std::deque<std::vector<StoredRaiiLocal>> raiiSets_;
  // Canonical-key lookup for the tables (key = unambiguous field dump of
  // the set's contents; see setKey helpers in the .cpp).
  std::unordered_map<std::string, uint32_t> scopeSetIds_;
  std::unordered_map<std::string, uint32_t> guardSetIds_;
  std::unordered_map<std::string, uint32_t> raiiSetIds_;

  // A wider key keeps all 32-bit string ids distinct from DenseMap sentinels.
  using ContextLists = llvm::DenseMap<uint64_t, llvm::SmallVector<size_t, 1>>;
  // Keyed by usr id; the *Display_ twins are keyed by display-name id and
  // carry only contexts whose display differs from the usr, so by-name
  // queries keep working after the F8 identity shift.
  ContextLists byCallee_;
  ContextLists byCaller_;
  ContextLists byCalleeDisplay_;
  ContextLists byCallerDisplay_;
  // Spelling -> contexts. Vector-valued (F8): macro expansion gives several
  // call sites one spelling; contextAtSite disambiguates by caller.
  ContextLists bySite_;
  // TU provenance reverse index: removeTU visits exactly the TU's own
  // contexts instead of scanning all of them (6.37M on the llvm testbed).
  // Contexts recorded without a tuPath (hand-built tests, pre-provenance
  // snapshots) land in noProvenance_ and keep the legacy callSite-prefix
  // fallback.
  std::unordered_map<SId, std::vector<size_t>> byTu_;
  std::vector<size_t> noProvenance_;
  size_t liveCount_ = 0;
  // Set by a LoadMode::AbsorbOnly snapshot load: only the records, the
  // string table and the set tables were built, so the index is good as
  // the argument of absorb and for nothing else. Lookups and mutation
  // are a contract violation (asserted; mutation is ignored in release,
  // lookups find nothing).
  bool absorbOnly_ = false;
};

class PchCache;

// Build a ControlFlowIndex from a compilation database (Phase 3, after call
// graph construction). The CallGraph is used to resolve callee noexcept specs.
// If collapsePaths is non-empty, call site contexts within collapsed paths are
// skipped (same filtering as buildCallGraph).
// threadCount=0 uses hardware_concurrency; threadCount=1 forces serial.
// pchCache, if non-null, provides compiled PCH binaries for faster parsing.
// channelCfg/channelsOut are opt-in (see ChannelIndex.h): channel-site
// matching only runs when channelsOut is non-null, so existing callers that
// don't pass it pay zero extra traversal cost.
ControlFlowIndex
buildControlFlowIndex(const clang::tooling::CompilationDatabase &compDb,
                      const std::vector<std::string> &files,
                      const CallGraph &graph,
                      const std::vector<std::string> &collapsePaths = {},
                      unsigned threadCount = 0,
                      const PchCache *pchCache = nullptr,
                      const std::string &sysroot = "",
                      const LockTypeConfig &lockCfg = {},
                      const ChannelTypeConfig &channelCfg = {},
                      ChannelIndex *channelsOut = nullptr);

// Index a single TU into an existing ControlFlowIndex (Phase 3).
// Call cfIndex.removeTU(file) first when re-indexing a changed file.
void indexTUControlFlow(ControlFlowIndex &index,
                        const clang::tooling::CompilationDatabase &compDb,
                        const std::string &file,
                        const CallGraph &graph,
                        const std::vector<std::string> &collapsePaths = {},
                        const PchCache *pchCache = nullptr,
                        const std::string &sysroot = "",
                        const LockTypeConfig &lockCfg = {},
                        const ChannelTypeConfig &channelCfg = {},
                        ChannelIndex *channelsOut = nullptr);

// ============================================================================
// Combined bake — ONE frontend parse per TU
// ============================================================================

struct BakedIndexes {
  CallGraph graph;
  ControlFlowIndex cfIndex;
  ChannelIndex channels;
  // Symbol reference facts (ReferenceIndex.h); empty when the bake was
  // asked not to record them.
  ReferenceIndex references;
  // Every file each TU's parse opened (see FileStamp.h); a TU whose parse
  // crashed before the end of the TU has no entry.
  TuDependencies deps;
  // How every requested TU's parse ended (see TuOutcome.h): Indexed,
  // Partial (parse errors, facts from a partial AST), Crashed (guard
  // fired, no facts), Skipped (no compile command). Under an isolated
  // bake the parent adds Poisoned for the TUs whose worker died.
  TuOutcomes outcomes;
  // What runs before `main`: dynamic initializers and constructor
  // functions (StaticInit.h), in canonical order. Filled by bakeIndexes;
  // in memory only (the saved index does not carry them).
  StaticInitFacts staticInits;
};

// Build both indexes in a single frontend parse per TU: the node/hierarchy
// index, edge building, and control-flow context extraction all run over
// the same ASTContext. Equivalent query results to the historical
// three-parse build at one-third the frontend cost: the two builds that
// used to need cross-TU Phase-1 data (virtual-dispatch fan-out and the
// function-pointer-through-return join) are deferred to query time
// (CallGraph::calleesOf/callersOf), which also keeps incremental reindexing
// consistent with a full rebuild.
// When `stats` is non-null, per-phase wall times and per-TU parse timings
// and outcomes are recorded into it (see BuildStats.h).
// When `preTu` is non-null it is called with the TU path immediately before
// that TU's frontend parse starts (worker mode prints its WORKER-TU stderr
// marker through this); under a parallel bake it may be called concurrently.
// channelCfg is opt-in: an empty (default) config means out.channels stays
// empty and the AST visitor does no channel-matching work at all.
BakedIndexes bakeIndexes(const clang::tooling::CompilationDatabase &compDb,
                         const std::vector<std::string> &files,
                         const std::vector<std::string> &collapsePaths = {},
                         unsigned threadCount = 0,
                         const PchCache *pchCache = nullptr,
                         const std::string &sysroot = "",
                         const LockTypeConfig &lockCfg = {},
                         BuildStats *stats = nullptr,
                         std::function<void(const std::string &)> preTu =
                             nullptr,
                         const ChannelTypeConfig &channelCfg = {},
                         bool recordReferences = true);

// Index an already-parsed ASTContext in a single pass (used by the Clang
// frontend plugin vycor_megascope_plugin to emit per-TU .vycs snapshots
// during normal compilation without re-parsing).
BakedIndexes bakeParsedTU(clang::ASTContext &ctx, const std::string &tuPath,
                          const std::vector<std::string> &collapsePaths = {},
                          const LockTypeConfig &lockCfg = {},
                          const ChannelTypeConfig &channelCfg = {},
                          bool recordReferences = true);

} // namespace vycor

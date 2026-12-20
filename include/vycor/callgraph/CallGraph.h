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

#include "vycor/callgraph/StringInterner.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace vycor {

enum class EdgeKind {
  DirectCall,
  VirtualDispatch,
  FunctionPointer,
  ConstructorCall,
  DestructorCall,
  OperatorCall,
  TemplateInstantiation,
  // A lambda expression or closure object invoked directly or through
  // std::function. Distinct from FunctionPointer because closures carry
  // captured state.
  LambdaCall,
  // A callable handed to a concurrency primitive (std::thread, std::jthread,
  // std::async, std::packaged_task, std::invoke, std::bind). The edge points
  // from the spawner to the target callable; execContext records which
  // primitive triggered the edge.
  ThreadEntry,
  // Deferred function-pointer-through-return edge: `auto v = pick(); v();`
  // or `spawn(v)`. The stored edge's callee is the *returning* function
  // (pick), not the eventual target. At query time calleesOf/callersOf join
  // the edge through the functionReturns_ relation and synthesize
  // FunctionPointer (or ThreadEntry, per execContext) edges to each function
  // `pick` is known to return; the raw edge itself is never materialized.
  // Deferring the join keeps edge building free of cross-TU reads (the last
  // blocker to the single-parse bake pipeline) and keeps incremental
  // reindexing correct: returns recorded later become visible to existing
  // call sites without re-baking them.
  FunctionPointerReturn
};

enum class Confidence {
  Proven,
  Plausible,
  Unknown
};

// Where the callee runs relative to the caller. Recorded on CallGraphEdge so
// queries can answer "does this callback run synchronously or on another
// thread/task?" without a second index join.
enum class ExecutionContext {
  Synchronous,
  ThreadSpawn,
  AsyncTask,
  PackagedTask,
  Invoke
};

struct CallGraphNode {
  std::string qualifiedName; // display name (humans and LLMs query by this)
  std::string file;
  unsigned line = 0;
  bool isEntryPoint = false;
  bool isVirtual = false;
  std::string enclosingClass;
  // Canonical identity (Clang USR, or a vycor-lambda:/vycor-synth: fallback;
  // see docs/design-f8-usr-identity.md). Kept after the fields above so
  // pre-USR aggregate initializers stay valid; addNode falls back to
  // qualifiedName when empty, which keeps hand-built (name-only) graphs
  // working unchanged.
  std::string usr;
  // Some TU of the bake read a definition of this function: a written
  // body, a template instantiation's body, or the code the compiler writes
  // for an implicit special member. False for a function the indexed TUs
  // only declare (prebuilt code, an `extern template` member whose body
  // was not instantiated): its calls are unknown, not absent. Last, like
  // usr. Merged by OR across TUs.
  bool hasBody = false;
};

struct CallGraphEdge {
  // Identity fields. Visitors pass USR strings here; hand-built graphs pass
  // display names (which addNode's fallback makes the usr, so the two stay
  // consistent). Query results (calleesOf/callersOf) materialize these as
  // DISPLAY names; the precise identities ride in callerUsr/calleeUsr.
  std::string callerName;
  std::string calleeName;
  EdgeKind kind;
  Confidence confidence;
  std::string callSite;
  unsigned indirectionDepth = 0;
  ExecutionContext execContext = ExecutionContext::Synchronous;
  // Filled in materialized query results only; ignored by addEdge.
  std::string callerUsr;
  std::string calleeUsr;
};

// Thread-safety contract: mutating methods (addNode, addEdge, add*, removeTU,
// compact) lock the internal mutex and may be called concurrently. Read
// methods (calleesOf, callersOf, findNode, getOverrides, ...) do NOT lock;
// they are safe only when no mutation can run concurrently. The multi-TU
// builder relies on phase barriers for this: Phase 2 workers read only maps
// that Phase 1 finished writing (hierarchy, overrides, function returns)
// before the pool barrier, while Phase 2's own writes touch disjoint state
// (nodes_/edges_/outEdges_/inEdges_). Queries run only over a finished
// index, never next to a mutation. Revisit before adding concurrent reads.
//
// calleesOf/callersOf return edges by value (the result can contain
// synthesized virtual-dispatch expansions that have no stored counterpart),
// so query results never dangle. edges_ remains a deque so that internal
// indices stay stable across growth; compact() rewrites them.
class CallGraph {
public:
  CallGraph() = default;
  CallGraph(CallGraph &&other) noexcept;
  CallGraph &operator=(CallGraph &&other) noexcept;
  CallGraph(const CallGraph &) = delete;
  CallGraph &operator=(const CallGraph &) = delete;

  void addNode(CallGraphNode node, const std::string &tuPath = "");
  void addEdge(CallGraphEdge edge, const std::string &tuPath = "");

  /// Test seam (crash-guard fault injection): when set, every addEdge on
  /// any graph calls `hook` with the edge while holding that graph's lock.
  /// Never set in production. Pass nullptr to clear.
  using EdgeInsertHook = void (*)(const CallGraphEdge &edge);
  static void setEdgeInsertHookForTesting(EdgeInsertHook hook);

  // ------------------------------------------------------------------
  // By-name resolution (F8). Nodes are keyed by USR; public by-name
  // queries accept either a usr or a display name and resolve:
  //   1. exact-usr match (a registered node keyed by the string),
  //   2. display-name candidates via byName_ (0 -> empty; 1 -> that usr;
  //      N -> the UNION of the per-candidate results),
  //   3. otherwise the string itself as an unregistered endpoint id
  //      (usr and display coincide for endpoints without nodes).
  // ------------------------------------------------------------------

  // All node usr strings a name resolves to (empty if unknown).
  std::vector<std::string> usrsForName(const std::string &name) const;

  // Query the graph. Virtual dispatch is expanded at query time: for every
  // stored Plausible VirtualDispatch edge (caller -> static target), edges
  // to all transitive overrides of the static target are synthesized into
  // the result. The builder records only the static-target edge, so
  // overrides indexed after the call site (incremental reindex) are visible
  // to existing call sites without re-baking. Proven VirtualDispatch edges
  // (exact concrete type known at the call site) are never expanded.
  std::vector<CallGraphEdge> calleesOf(const std::string &name) const;
  std::vector<CallGraphEdge> callersOf(const std::string &name) const;

  // ------------------------------------------------------------------
  // Id-level query API for traversal-heavy tools (path search, lock DFS).
  // Works entirely in interned ids: no string materialization per hop,
  // no string-keyed visited sets. Same expansion semantics as
  // callersOf/calleesOf (virtual dispatch + deferred function-return
  // joins). Resolve ids through interner() only for the survivors.
  // ------------------------------------------------------------------

  // Lightweight edge view in interned-id space.
  struct EdgeRef {
    StringInterner::Id caller;
    StringInterner::Id callee;
    StringInterner::Id callSite;
    EdgeKind kind;
    Confidence confidence;
    ExecutionContext execContext;
    uint32_t indirectionDepth;
  };

  // All caller-side edges reaching `callee` (stored + synthesized), in id
  // space. Exactly the edge set callersOf materializes.
  std::vector<EdgeRef> callerRefsOf(StringInterner::Id callee) const;

  // All callee-side edges leaving `caller` (stored + synthesized), in id
  // space. Exactly the edge set calleesOf materializes.
  std::vector<EdgeRef> calleeRefsOf(StringInterner::Id caller) const;
  // The same into `out` (cleared first), so a walk reuses one buffer.
  void calleeRefsOf(StringInterner::Id caller, std::vector<EdgeRef> &out) const;

  // Count of live stored in-edges (cheap: no materialization or virtual
  // expansion). Used as a hub heuristic by path-walking tools. The id
  // overload avoids the name lookup in inner loops.
  [[nodiscard]] size_t storedInDegree(const std::string &name) const;
  [[nodiscard]] size_t storedInDegree(StringInterner::Id id) const noexcept;

  // True when `id` is a registered node USR or a live edge endpoint
  // (including synthesized virtual-dispatch or function-return targets),
  // tested directly without allocating EdgeRef vectors or round-tripping
  // through strings.
  [[nodiscard]] bool isReferencedId(StringInterner::Id id) const;

  // Display name for a USR id: the registered node's qualifiedName when a
  // node exists, else the interned string itself. O(1) without UTF-8 or
  // string-interner re-hashing.
  [[nodiscard]] const std::string &
  displayNameOf(StringInterner::Id usrId) const;

  // The node registered under a USR id, or null. O(1).
  [[nodiscard]] const CallGraphNode *
  findNodeById(StringInterner::Id usrId) const;

  [[nodiscard]] size_t nodeCount() const noexcept;
  [[nodiscard]] size_t edgeCount() const noexcept;

  std::vector<const CallGraphNode *> allNodes() const;

  // Whole-graph scans in id space, for analyses that build their own flat
  // tables (deps/DependencyAudit). Storage order: it follows TU and
  // insertion order, so a consumer must not let it reach its output. No
  // virtual-dispatch expansion and no function-return join — exactly the
  // stored records. Like every read, valid only on a finished index.
  //   fn(StringInterner::Id usr, const CallGraphNode &node)
  template <typename Fn> void forEachNode(Fn &&fn) const {
    for (const auto &entry : nodes_)
      fn(entry.first, entry.second);
  }
  //   fn(const EdgeRef &edge)
  /// The public edge record of a reference: both display names, both usrs
  /// and the call-site spelling resolved to strings. What calleesOf and
  /// callersOf return per edge; a scan that keeps few edges filters the
  /// references and resolves only what it keeps.
  [[nodiscard]] CallGraphEdge edgeOf(const EdgeRef &ref) const {
    return materialize(ref);
  }

  /// Visit every display name a registered node carries:
  /// fn(const std::string &name, const CallGraphNode &node,
  ///    llvm::ArrayRef<StringInterner::Id> usrIds).
  /// `node` is the one findNode(name) returns (the node whose usr is the
  /// name itself when there is one, else the smallest usr among the
  /// carriers); `usrIds` are the carriers. Unordered.
  template <typename Fn> void forEachDisplayName(Fn &&fn) const {
    for (const auto &entry : byName_) {
      const llvm::SmallVector<SId, 1> &usrIds = entry.second;
      const CallGraphNode *node = nullptr;
      auto exact = nodes_.find(static_cast<SId>(entry.first));
      if (exact != nodes_.end()) {
        node = &exact->second;
      } else {
        for (SId usrId : usrIds) {
          auto it = nodes_.find(usrId);
          if (it != nodes_.end() && (!node || it->second.usr < node->usr))
            node = &it->second;
        }
      }
      if (node)
        fn(interner_.resolve(static_cast<SId>(entry.first)), *node,
           llvm::ArrayRef<SId>(usrIds));
    }
  }

  template <typename Fn> void forEachStoredEdge(Fn &&fn) const {
    for (const StoredEdge &se : edges_)
      if (se.refs != 0)
        fn(EdgeRef{se.caller, se.callee, se.callSite, se.kind, se.confidence,
                   se.execContext, se.indirectionDepth});
  }

  // Accepts a usr or a display name. Ambiguous display names resolve to the
  // candidate with the smallest usr string (deterministic; PR C surfaces
  // ambiguity through the disambiguation contract — findNode is used by
  // tools for metadata display).
  const CallGraphNode *findNode(const std::string &qualifiedName) const;

  // Class hierarchy tracking.
  void addDerivedClass(const std::string &baseClass,
                       const std::string &derivedClass,
                       const std::string &tuPath = "");
  std::vector<std::string>
  getDerivedClasses(const std::string &baseClass) const;
  std::vector<std::string>
  getAllDerivedClasses(const std::string &baseClass) const;

  // Virtual method override tracking.
  void addMethodOverride(const std::string &baseMethod,
                         const std::string &overrideMethod,
                         const std::string &tuPath = "");
  std::vector<std::string>
  getOverrides(const std::string &baseMethod) const;

  // Transitive closure over the override relation: all methods that
  // (directly or through intermediate classes) override baseMethod.
  std::vector<std::string>
  getTransitiveOverrides(const std::string &baseMethod) const;

  // Inverse closure: all methods that the given method transitively
  // overrides (its base-class declarations, walking up the hierarchy).
  std::vector<std::string>
  getOverriddenBases(const std::string &method) const;

  // Effective implementation mapping: which concrete classes use a given
  // method implementation for virtual dispatch.
  void addEffectiveImpl(const std::string &concreteClass,
                        const std::string &implMethod,
                        const std::string &tuPath = "");
  std::vector<std::string>
  getClassesForImpl(const std::string &implMethod) const;

  // Function pointer return value tracking.
  void addFunctionReturn(const std::string &funcName,
                         const std::string &returnedFunc,
                         const std::string &tuPath = "");
  std::set<std::string>
  getFunctionReturns(const std::string &funcName) const;

  // Merge another graph into this one, id-remapped (the worker-shard merge,
  // and the merge primitive for any future distributed/incremental-shard
  // scheme). The shard's strings are interned here once; nodes merge with
  // addNode's backfill-union semantics; edges go through the edgeIndex_
  // dedup probe, so identical edges registered by different shards
  // accumulate refs exactly as multi-TU registrations do in-process; the
  // relation maps keep their forward+reverse dedup semantics; and TU
  // provenance (tuEdges_/nodeContributors_/tuNodes_) carries over, so
  // removeTU afterwards behaves as if the shard's TUs had been baked here.
  // Locks this->mutex_ then shard.mutex_: the shard is logically immutable
  // during absorb (single-threaded parent), its mutex is held only to keep
  // the private-state-reads-hold-the-lock discipline.
  void absorb(const CallGraph &shard);

  // Per-TU incremental re-indexing. removeTU drops the given TU's
  // contribution: each of its edge registrations is released, and an edge
  // is tombstoned only when its last contributor is removed (header-inlined
  // code registers the same edge from many TUs). Nodes contributed only by
  // this TU are removed. Returns the number of edges fully removed.
  size_t removeTU(const std::string &tuPath);
  // The same for several TUs at once, scrubbing each affected adjacency
  // vector once for the whole set (the warm refresh's drop + dirty set).
  size_t removeTUs(const std::vector<std::string> &tuPaths);

  // Compact the edge storage, eliminating tombstones.
  void compact();

  [[nodiscard]] const StringInterner &interner() const noexcept {
    return interner_;
  }

  // Pre-size node/edge tables for a known bulk insert (snapshot load).
  void reserveNodes(size_t n);
  void reserveEdges(size_t n);

private:
  using SId = StringInterner::Id;

  // Producers hand in raw bytes, which are stored as index text
  // (callgraph/Utf8.h); lookups take index text, or convert raw bytes.
  SId internRaw(const std::string &s);
  SId contributorId(const std::string &tuPath);
  std::optional<SId> findText(const std::string &s) const;

  // Compact interned edge record. Public queries materialize CallGraphEdge
  // (with resolved strings) on demand; nothing outside CallGraph sees this.
  struct StoredEdge {
    SId caller;
    SId callee;
    SId callSite;
    EdgeKind kind;
    Confidence confidence;
    ExecutionContext execContext;
    uint32_t indirectionDepth;
    // Number of registrations (one per addEdge call, TU-tagged or not).
    // 0 = tombstone.
    uint32_t refs;
  };

  // Content identity for dedup: every semantic field participates, so
  // edges that differ only in confidence or execution context stay
  // distinct.
  struct EdgeKey {
    SId caller, callee, callSite;
    uint8_t kind, confidence, execContext;
    // 0 for every edge's key. The dedup map's empty and tombstone keys
    // carry 1 and 2 here, so no stored field value, whatever a snapshot
    // holds, can equal them.
    uint8_t vacancy;
    uint32_t indirectionDepth;
    bool operator==(const EdgeKey &o) const {
      return caller == o.caller && callee == o.callee &&
             callSite == o.callSite && kind == o.kind &&
             confidence == o.confidence && execContext == o.execContext &&
             vacancy == o.vacancy && indirectionDepth == o.indirectionDepth;
    }
  };
  struct EdgeKeyInfo {
    static EdgeKey getEmptyKey() { return {0, 0, 0, 0, 0, 0, 1, 0}; }
    static EdgeKey getTombstoneKey() { return {0, 0, 0, 0, 0, 0, 2, 0}; }
    static unsigned getHashValue(const EdgeKey &k) {
      // The table masks the low bits, so every field is folded through a
      // 64-bit finalizer.
      uint64_t h = (static_cast<uint64_t>(k.caller) << 32) | k.callee;
      h *= 0x9e3779b97f4a7c15ull;
      h ^= (static_cast<uint64_t>(k.callSite) << 32) | k.indirectionDepth;
      h *= 0xbf58476d1ce4e5b9ull;
      h ^= (static_cast<uint64_t>(k.kind) << 16) |
           (static_cast<uint64_t>(k.confidence) << 8) | k.execContext;
      h ^= h >> 31;
      h *= 0x94d049bb133111ebull;
      h ^= h >> 29;
      return static_cast<unsigned>(h);
    }
    static bool isEqual(const EdgeKey &a, const EdgeKey &b) { return a == b; }
  };

  static EdgeKey keyOf(const StoredEdge &se) {
    return {se.caller,
            se.callee,
            se.callSite,
            static_cast<uint8_t>(se.kind),
            static_cast<uint8_t>(se.confidence),
            static_cast<uint8_t>(se.execContext),
            0,
            se.indirectionDepth};
  }

  // The TUs that registered a node: ascending, unique. A bake's node has
  // one contributor, so the first ids are stored inline.
  class ContributorSet {
  public:
    /// Whether `id` was added (false when it was already present).
    bool insert(SId id) {
      if (ids_.empty() || ids_.back() < id) {
        ids_.push_back(id);
        return true;
      }
      auto it = std::lower_bound(ids_.begin(), ids_.end(), id);
      if (*it == id)
        return false;
      ids_.insert(it, id);
      return true;
    }
    /// Add every id of `sorted` (ascending, unique) in one pass over both
    /// lists, appending the ids that were not present to `added`.
    void insertSorted(llvm::ArrayRef<SId> sorted,
                      llvm::SmallVectorImpl<SId> &added) {
      if (ids_.empty()) {
        ids_.assign(sorted.begin(), sorted.end());
        added.append(sorted.begin(), sorted.end());
        return;
      }
      llvm::SmallVector<SId, 2> merged;
      merged.reserve(ids_.size() + sorted.size());
      const SId *mine = ids_.begin();
      const SId *const mineEnd = ids_.end();
      for (SId id : sorted) {
        while (mine != mineEnd && *mine < id)
          merged.push_back(*mine++);
        if (mine != mineEnd && *mine == id) {
          ++mine;
        } else {
          added.push_back(id);
        }
        merged.push_back(id);
      }
      merged.append(mine, mineEnd);
      ids_ = std::move(merged);
    }
    void erase(SId id) {
      auto it = std::lower_bound(ids_.begin(), ids_.end(), id);
      if (it != ids_.end() && *it == id)
        ids_.erase(it);
    }
    [[nodiscard]] bool empty() const noexcept { return ids_.empty(); }
    [[nodiscard]] size_t size() const noexcept { return ids_.size(); }
    [[nodiscard]] const SId *begin() const noexcept { return ids_.begin(); }
    [[nodiscard]] const SId *end() const noexcept { return ids_.end(); }

  private:
    llvm::SmallVector<SId, 2> ids_;
  };

  CallGraphEdge materialize(const EdgeRef &r) const;

  // usr ids a name resolves to (see the by-name resolution comment above).
  std::vector<SId> resolveUsrIds(const std::string &name) const;

  // Display name for a usr id: the registered node's qualifiedName, else
  // the usr string itself (endpoints without nodes have usr == display).
  const std::string &displayFor(SId usrId) const;

  // Snapshot serialization reads provenance maps (tuEdges_,
  // nodeContributors_) and edge storage that have no public accessors;
  // deserialization goes through the public API.
  friend class SnapshotIO;
  friend class MegascopeBridge;

  mutable std::mutex mutex_;
  StringInterner interner_;
  // Consecutive registrations from one TU share the same provenance id.
  // Keep the raw path so distinct byte sequences retain their index escaping.
  std::string lastContributorPath_;
  SId lastContributorId_ = 0;
  // Keyed by usr id (F8); qualifiedName is display-only.
  std::unordered_map<SId, CallGraphNode> nodes_;
  // Disambiguation index: display-name id -> usr ids of registered nodes
  // carrying that display name. Maintained by addNode/absorb/removeTU and
  // rebuilt on snapshot load.
  // A wider key keeps all 32-bit string ids distinct from DenseMap sentinels.
  llvm::DenseMap<uint64_t, llvm::SmallVector<SId, 1>> byName_;
  // deque, not vector: indices into this container are held by the maps
  // below and must stay stable across growth (see class comment).
  std::deque<StoredEdge> edges_;
  llvm::DenseMap<EdgeKey, size_t, EdgeKeyInfo> edgeIndex_;
  using EdgeLists = llvm::DenseMap<uint64_t, llvm::SmallVector<size_t, 1>>;
  EdgeLists outEdges_;
  EdgeLists inEdges_;

  std::unordered_map<SId, std::vector<SId>> derivedClasses_;
  std::unordered_map<SId, std::vector<SId>> methodOverrides_;
  // Reverse of methodOverrides_: override -> base methods it overrides.
  // Maintained by addMethodOverride; used by callersOf expansion.
  std::unordered_map<SId, std::vector<SId>> overrideBases_;
  std::unordered_map<SId, std::set<SId>> effectiveImplClasses_;
  std::unordered_map<SId, std::set<SId>> functionReturns_;
  // Reverse of functionReturns_: returned function -> functions returning it.
  // Drives callersOf expansion of FunctionPointerReturn edges.
  std::unordered_map<SId, std::vector<SId>> returnedBy_;

  // Per-TU provenance tracking for incremental re-indexing.
  std::unordered_map<SId, std::vector<size_t>> tuEdges_;
  std::unordered_map<SId, ContributorSet> nodeContributors_;
  // Reverse of nodeContributors_: TU -> node ids it contributed (appended on
  // first contribution only). Lets removeTU visit exactly the TU's own
  // nodes instead of scanning every node in the graph.
  std::unordered_map<SId, std::vector<SId>> tuNodes_;
  size_t liveEdgeCount_ = 0;
  // Set by a LoadMode::ReadOnly snapshot load (the provenance maps above
  // were skipped) and by an AbsorbOnly one (the lookup maps were): either
  // way mutation would corrupt the graph. Every mutator
  // returns unchanged on it (Release too) and warns once.
  bool readOnly_ = false;

  // Transitive closure helpers over the override relation (callers must
  // not hold mutex_; these only read maps written during Phase 1).
  std::vector<SId> transitiveClosure(
      SId start,
      const std::unordered_map<SId, std::vector<SId>> &relation) const;
};

} // namespace vycor

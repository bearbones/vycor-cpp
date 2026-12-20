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

#include "vycor/check/DeadCodeAnalyzer.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringSet.h"

#include <algorithm>
#include <deque>
#include <tuple>

namespace vycor {

DeadCodeAnalyzer::DeadCodeAnalyzer(
    const CallGraph &graph, const std::vector<std::string> &entryPoints,
    const std::vector<std::string> &publicApi)
    : graph_(graph), entryPoints_(entryPoints),
      publicApi_(publicApi.begin(), publicApi.end()) {}

void DeadCodeAnalyzer::analyzePessimistic() {
  pessimisticAlive_.clear();
  bfs(/*includeVirtualPlausible=*/false, pessimisticAlive_);
}

void DeadCodeAnalyzer::analyzeOptimistic() {
  optimisticAlive_.clear();
  bfs(/*includeVirtualPlausible=*/true, optimisticAlive_);
}

void DeadCodeAnalyzer::bfs(bool includeVirtualPlausible, AliveSet &aliveIds) {
  // Walk in interned-id space over calleeRefsOf so two overloads sharing a
  // display name keep disjoint reachability AND we avoid copying 5 strings
  // per edge across the entire call graph.
  using SId = StringInterner::Id;
  const StringInterner &interner = graph_.interner();
  std::deque<SId> queue;
  // The current node's edges; refilled per node.
  std::vector<CallGraph::EdgeRef> edges;

  auto seed = [&](const std::string &name) {
    for (const auto &usr : graph_.usrsForName(name)) {
      if (auto id = interner.find(usr)) {
        if (aliveIds.insert(*id).second)
          queue.push_back(*id);
      }
    }
  };
  for (const auto &ep : entryPoints_)
    seed(ep);
  for (const auto &api : publicApi_)
    seed(api);

  // Track which classes have their constructors reachable.
  llvm::StringSet<> constructedClasses;

  // Track VirtualDispatch Plausible edges deferred because the target's class
  // wasn't yet constructed. Re-checked when new classes are constructed.
  std::vector<SId> deferredVirtualTargets;

  // A derived class's constructor constructing its base: the object is
  // the derived class's, so the base's own overrides are no dispatch
  // target on its account. A derived constructor initializes each base
  // once, so a second construction of the base's type there (a member, a
  // local, a new-expression) is a complete object.
  auto constructsBaseSubobject = [&](SId callerId,
                                     const std::string &calleeClass) {
    const CallGraphNode *caller = graph_.findNodeById(callerId);
    if (!caller || caller->enclosingClass.empty() ||
        caller->enclosingClass == calleeClass)
      return false;
    const llvm::StringRef cls = caller->enclosingClass;
    const llvm::StringRef name = caller->qualifiedName;
    const size_t sep = cls.rfind("::");
    const llvm::StringRef simple =
        sep == llvm::StringRef::npos ? cls : cls.substr(sep + 2);
    if (!name.starts_with(cls) || !name.ends_with(simple) ||
        name.size() != cls.size() + 2 + simple.size())
      return false; // not one of the caller class's constructors
    bool derives = false;
    for (const std::string &derived : graph_.getDerivedClasses(calleeClass))
      if (derived == caller->enclosingClass) {
        derives = true;
        break;
      }
    if (!derives)
      return false;
    unsigned constructions = 0;
    for (const auto &edge : graph_.calleeRefsOf(callerId)) {
      if (edge.kind != EdgeKind::ConstructorCall)
        continue;
      const CallGraphNode *ctor = graph_.findNodeById(edge.callee);
      if (ctor && ctor->enclosingClass == calleeClass && ++constructions > 1)
        return false;
    }
    return true;
  };

  auto isTargetClassConstructed = [&](SId calleeId) -> bool {
    const std::string &calleeUsr = interner.resolve(calleeId);
    for (const auto &cls : graph_.getClassesForImpl(calleeUsr)) {
      if (constructedClasses.contains(cls))
        return true;
    }
    if (const auto *node = graph_.findNode(calleeUsr)) {
      if (!node->enclosingClass.empty() &&
          constructedClasses.contains(node->enclosingClass))
        return true;
    }
    return false;
  };

  auto shouldFollowEdge = [&](const CallGraph::EdgeRef &edge) -> bool {
    if (edge.confidence == Confidence::Proven)
      return true;
    if (!includeVirtualPlausible)
      return false;
    if (edge.kind == EdgeKind::FunctionPointer)
      return true;
    if (edge.kind == EdgeKind::VirtualDispatch)
      return isTargetClassConstructed(edge.callee);
    return true;
  };

  // BFS with iterative re-checking for deferred virtual dispatch edges.
  bool changed = true;
  while (changed) {
    changed = false;

    while (!queue.empty()) {
      const SId current = queue.front();
      queue.pop_front();

      graph_.calleeRefsOf(current, edges);
      for (const auto &edge : edges) {
        if (edge.kind == EdgeKind::ConstructorCall) {
          const auto *calleeNode =
              graph_.findNode(interner.resolve(edge.callee));
          if (calleeNode && !calleeNode->enclosingClass.empty() &&
              !constructsBaseSubobject(current, calleeNode->enclosingClass)) {
            if (constructedClasses.insert(calleeNode->enclosingClass).second)
              changed = true;
          }
        }

        if (shouldFollowEdge(edge)) {
          if (aliveIds.insert(edge.callee).second)
            queue.push_back(edge.callee);
        } else if (includeVirtualPlausible &&
                   edge.kind == EdgeKind::VirtualDispatch &&
                   edge.confidence == Confidence::Plausible) {
          deferredVirtualTargets.push_back(edge.callee);
        }
      }
    }

    if (changed && includeVirtualPlausible) {
      std::vector<SId> stillDeferred;
      stillDeferred.reserve(deferredVirtualTargets.size());
      for (SId calleeId : deferredVirtualTargets) {
        if (aliveIds.contains(calleeId))
          continue;
        if (isTargetClassConstructed(calleeId)) {
          aliveIds.insert(calleeId);
          queue.push_back(calleeId);
          changed = true;
        } else {
          stillDeferred.push_back(calleeId);
        }
      }
      deferredVirtualTargets = std::move(stillDeferred);
    }
  }
}

std::vector<DeadCodeAnalyzer::NameVerdict>
DeadCodeAnalyzer::getNameVerdicts() const {
  // Alive sets hold usrs; verdicts are per DISPLAY name (the shape
  // consumers query by). When overloads share a display name the merged
  // entry takes the most-alive verdict, the by-name union view; the
  // usr-carrying tool responses expose the per-overload split.
  std::vector<NameVerdict> verdicts;
  verdicts.reserve(graph_.nodeCount());
  graph_.forEachDisplayName(
      [&](const std::string &name, const CallGraphNode &node,
          llvm::ArrayRef<StringInterner::Id> usrIds) {
        Liveness liveness = Liveness::Dead;
        for (StringInterner::Id usrId : usrIds) {
          if (pessimisticAlive_.contains(usrId)) {
            liveness = Liveness::Alive;
            break;
          }
          if (optimisticAlive_.contains(usrId))
            liveness = Liveness::OptimisticallyAlive;
        }
        verdicts.push_back({&name, &node, liveness});
      });
  return verdicts;
}

std::unordered_map<std::string, Liveness>
DeadCodeAnalyzer::getResults() const {
  std::unordered_map<std::string, Liveness> results;
  const std::vector<NameVerdict> verdicts = getNameVerdicts();
  results.reserve(verdicts.size());
  for (const NameVerdict &v : verdicts)
    results.emplace(*v.name, v.liveness);
  return results;
}

bool isSystemPath(llvm::StringRef path) {
  if (path.empty())
    return false;
  static constexpr llvm::StringLiteral prefixes[] = {
      "/usr/include/",       "/usr/lib/",
      "/usr/local/include/", "/usr/local/lib/",
      "/Library/Developer/", "/Applications/Xcode",
      "/opt/homebrew/",
  };
  for (auto p : prefixes) {
    if (path.starts_with(p))
      return true;
  }
  // Compiler-internal and SDK include directories, e.g. /opt/llvm-20/lib/clang/20/include.
  if (path.contains("/lib/clang/") || path.contains("/lib/gcc/") ||
      path.contains(".sdk/usr/include/") || path.contains("/include/c++/"))
    return true;
  return false;
}

std::vector<Diagnostic> DeadCodeAnalyzer::getDiagnostics() const {
  std::vector<Diagnostic> diags;

  for (const NameVerdict &verdict : getNameVerdicts()) {
    const CallGraphNode *node = verdict.node;
    const std::string &name = *verdict.name;

    // Skip system/library functions (a standard-library instantiation
    // reached only from dead code is the user's dead code, reported there).
    if (node->file.find("<") == 0 || isSystemPath(node->file))
      continue;

    if (verdict.liveness == Liveness::Dead) {
      Diagnostic diag;
      diag.kind = Diagnostic::DeadCode_Pessimistic;
      diag.callLocation =
          node->file + ":" + std::to_string(node->line);
      diag.resolvedDecl = name;
      diag.message = "Dead code: " + name +
                     " is not reachable from any entry point.";
      diags.push_back(std::move(diag));
    } else if (verdict.liveness == Liveness::OptimisticallyAlive) {
      Diagnostic diag;
      diag.kind = Diagnostic::DeadCode_Optimistic;
      diag.callLocation =
          node->file + ":" + std::to_string(node->line);
      diag.resolvedDecl = name;
      diag.message =
          "Possibly dead code: " + name +
          " is only reachable through plausible (not proven) call paths.";
      diags.push_back(std::move(diag));
    }
  }

  std::sort(diags.begin(), diags.end(),
            [](const Diagnostic &a, const Diagnostic &b) {
              return std::tie(a.callLocation, a.resolvedDecl, a.kind) <
                     std::tie(b.callLocation, b.resolvedDecl, b.kind);
            });
  return diags;
}

} // namespace vycor

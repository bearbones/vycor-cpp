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

#include "vycor/callgraph/CallGraph.h"
#include "vycor/check/GlobalIndex.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringRef.h"

#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace vycor {

enum class Liveness {
  Alive,              // Reachable via proven paths.
  OptimisticallyAlive, // Reachable only via plausible paths.
  Dead                // Not reachable.
};

// A path in a system or SDK include or library directory: a function
// defined there (a standard-library instantiation) is no code the user
// could delete.
bool isSystemPath(llvm::StringRef path);

class DeadCodeAnalyzer {
public:
  DeadCodeAnalyzer(const CallGraph &graph,
                   const std::vector<std::string> &entryPoints,
                   const std::vector<std::string> &publicApi = {});

  // Run pessimistic analysis (Proven edges only).
  void analyzePessimistic();

  // Run optimistic analysis (Proven + Plausible edges).
  void analyzeOptimistic();

  // Get combined results: Alive if pessimistic says alive,
  // OptimisticallyAlive if only optimistic says alive, Dead otherwise.
  // Keyed by DISPLAY name; the reachability walk itself runs in usr space,
  // and overloads sharing a display name merge to the most-alive verdict.
  std::unordered_map<std::string, Liveness> getResults() const;

  // The same verdicts as a list, one entry per display name, with the
  // node CallGraph::findNode returns for that name. The pointers are into
  // the graph. Unordered.
  struct NameVerdict {
    const std::string *name;
    const CallGraphNode *node;
    Liveness liveness;
  };
  std::vector<NameVerdict> getNameVerdicts() const;

  // Emit Diagnostic entries for dead code.
  std::vector<Diagnostic> getDiagnostics() const;

private:
  const CallGraph &graph_;
  std::vector<std::string> entryPoints_;
  std::set<std::string> publicApi_;

  // usr ids (the walk runs in usr space; getNameVerdicts is the name view).
  using AliveSet = llvm::DenseSet<StringInterner::Id>;
  AliveSet pessimisticAlive_;
  AliveSet optimisticAlive_;

  void bfs(bool includeVirtualPlausible, AliveSet &alive);
};

} // namespace vycor

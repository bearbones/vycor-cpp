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

#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace vycor {

class GlobalIndex;
struct AnalysisOptions;
struct FunctionOverloadEntry;

// ============================================================================
// TuProbe — what one TU's parse holds that the phase-2 analyzer would read
// ============================================================================
//
// The phase-2 analyzer (AnalyzerVisitor, check/Analyzer.h) needs a TU's AST
// and the merged GlobalIndex at once, which is why a TU is parsed a second
// time after every TU was indexed. Most TUs have nothing for it to report.
//
// The phase-1 parse therefore also runs the analyzer's visitor in probe
// mode: the same traversal and the same AST-side conditions, recording what
// each visit would have asked the index instead of asking it. Once the
// index is complete, ProbeEvaluator decides from the probe alone whether
// the analyzer could report anything for the TU; only those TUs are parsed
// again, and their diagnostics come from the analyzer exactly as before.
//
// The decision may err only towards the second parse:
//   - calls and CTAD uses are recorded as the exact strings the analyzer
//     compares, and judged by the analyzer's own candidate classification;
//   - an implicit instantiation is a 32-bit key of (template, arguments),
//     so two different instantiations can share a key (a parse that then
//     reports nothing);
//   - the files of the TU are 64-bit hashes of their paths, the one place a
//     collision could hide a finding (a candidate's header taken for an
//     included one): about 2^-64 per (candidate header, included file)
//     pair.
struct TuProbe {
  // An unqualified call in the main file to an externally visible
  // namespace-scope function: the name the analyzer looks up, the resolved
  // callee's parameter types and the argument types as written.
  struct Call {
    std::string qualifiedName;
    std::vector<std::string> resolvedParamTypes;
    std::vector<std::string> argTypes;
  };
  // A variable in the main file whose type is a class template
  // specialization with an initializer: the template and the deduced type.
  struct Ctad {
    std::string templateName;
    std::string deducedType;
  };

  // False until one parse filled the probe: such a TU is always analyzed.
  // It stays false for a file with no compile command or with several, a
  // parse that never reached the end of the TU, and a TU whose phase 1 was
  // replayed from the --checkpoint journal.
  bool collected = false;
  std::vector<Call> calls;              // distinct
  std::vector<Ctad> ctads;              // distinct
  std::vector<uint32_t> instantiations; // instantiationKey values, ascending
  // fileHash of every file the parse entered, ascending. Left empty when
  // nothing above was recorded (nothing would be asked).
  std::vector<uint64_t> includedFiles;

  [[nodiscard]] bool recordedNothing() const noexcept {
    return calls.empty() && ctads.empty() && instantiations.empty();
  }
  // Sort and deduplicate the two id lists (after collection or decoding).
  void normalize();

  static uint32_t instantiationKey(llvm::StringRef templateName,
                                   llvm::StringRef args);
  static uint64_t fileHash(llvm::StringRef path);
};

// How the analyzer judges one overload the index holds against a call's
// resolved overload (see the scoring model in Analyzer.cpp).
enum class AdlCandidateVerdict {
  None,      // same signature, not viable, or strictly worse
  SameScore, // ties on every position (reported only with warnSameScore)
  Fallback,  // better on some position and worse on none
  Ambiguity, // better on some positions, worse on others
};

// A call prepared for candidate classification: the normalized argument
// and resolved-parameter types and the resolved overload's own scores.
// `viable` is false when the resolved overload itself cannot be scored
// against the call (an arity mismatch), in which case nothing is reported.
struct AdlCallShape {
  const std::vector<std::string> *resolvedParamTypes = nullptr;
  std::vector<std::string> argTypesN;
  std::vector<std::string> resolvedParamTypesN;
  std::vector<int> resolvedScores;
  bool viable = false;
};
AdlCallShape prepareAdlCall(const GlobalIndex &index,
                            const AnalysisOptions &opts,
                            const std::vector<std::string> &resolvedParamTypes,
                            const std::vector<std::string> &argTypes);
// The shape points at `resolvedParamTypes`: not a temporary.
AdlCallShape prepareAdlCall(const GlobalIndex &, const AnalysisOptions &,
                            std::vector<std::string> &&,
                            const std::vector<std::string> &) = delete;
AdlCandidateVerdict classifyAdlCandidate(const GlobalIndex &index,
                                         const AnalysisOptions &opts,
                                         const AdlCallShape &call,
                                         const FunctionOverloadEntry &entry);

// Decides, for one run's merged index and options, which TUs the phase-2
// analyzer has to see. Built once after phase 1; needsAnalysis is const
// and may be called from several threads.
class ProbeEvaluator {
public:
  ProbeEvaluator(const GlobalIndex &index, const AnalysisOptions &opts);

  // Whether AnalyzerVisitor could emit a diagnostic for the TU the probe
  // was collected from. Never false for a TU it would report on. The
  // probe's id lists are ascending (TuProbe::normalize).
  [[nodiscard]] bool needsAnalysis(const TuProbe &probe) const;

private:
  const GlobalIndex &index_;
  const AnalysisOptions &opts_;
  // Every explicit specialization the index holds: its instantiation key
  // and the hash of the header declaring it, ascending by key.
  std::vector<std::pair<uint32_t, uint64_t>> specializations_;

  [[nodiscard]] bool callNeedsAnalysis(const TuProbe &probe,
                                       const TuProbe::Call &call) const;
};

} // namespace vycor

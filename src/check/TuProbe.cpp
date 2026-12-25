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

#include "vycor/check/TuProbe.h"

#include "vycor/check/Analyzer.h"
#include "vycor/check/GlobalIndex.h"
#include "vycor/check/TypeNormalize.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/xxhash.h"

#include <algorithm>
#include <cassert>

namespace vycor {

namespace {

// ---- Overload-resolution heuristics ---------------------------------------
//
// The GlobalIndex stores parameter types as strings produced by
// QualType::getAsString(). We don't have the original QualTypes for invisible
// overloads, so we can't ask Clang's Sema to rank them against a call. These
// helpers implement a conservative string-based model good enough to (a)
// suppress the math-library false positives where unrelated overloads share
// the same operator name and arity, (b) recognize when a call would become
// ambiguous if an invisible overload were brought into the TU, and (c)
// optionally consult the GlobalIndex's TypeRelationIndex to accept
// candidates that would only be viable via an inheritance, user-defined
// conversion, or converting-constructor conversion.
//
// The string-based model is intentionally coarser than Clang Sema. Known
// limitations — documented here so future changes don't silently widen the
// gap:
//   - No template argument deduction: function templates (and templated
//     ctors/conversion ops) are skipped by the indexer.
//   - Single-hop only: A -> B -> C is not chained.
//   - Name-based class identity: no ODR, no canonical aliasing beyond what
//     the indexer's getCanonicalType() pass gives us.
//   - No overload partial ordering: tied candidates are flagged via
//     ADL_SameScore (opt-in) rather than ranked against each other.

// Per-position score under either the legacy or the convertibility-model
// scorer. Return values:
//   2 — exact normalized match (strong preference)
//   1 — convertible (legacy arithmetic rule, or a hit in the type relation
//       index when `modelConvertibility` is true)
//   0 — not convertible (filter: candidate is dropped by the caller)
//
// `res` is the resolved overload's parameter at the same position. We treat
// a candidate parameter matching the resolved one as a free pass because we
// know the resolved overload compiled against this argument — whatever
// conversion the resolved path used must also be available here.
int scoreParamMatch(const std::string &arg, const std::string &cand,
                    const std::string &res, const GlobalIndex &index,
                    bool modelConvertibility) {
  if (cand == arg)
    return 2;
  if (cand == res)
    return 1;
  // The builtin arithmetic types convert among themselves; this is decided
  // here, before the convertibility model is consulted.
  if (isArithmeticNormalizedType(cand) && isArithmeticNormalizedType(arg))
    return 1;
  if (modelConvertibility && index.typeRelations().isConvertible(arg, cand))
    return 1;
  return 0;
}

// Score a whole parameter list against the call's argument types. Returns
// an empty vector when the candidate is not viable (any position scored 0,
// or arity mismatch).
std::vector<int> scoreOverload(const std::vector<std::string> &argTypes,
                               const std::vector<std::string> &resolvedParamTypes,
                               const std::vector<std::string> &candidateParamTypes,
                               const GlobalIndex &index,
                               bool modelConvertibility) {
  if (candidateParamTypes.size() != argTypes.size() ||
      resolvedParamTypes.size() != argTypes.size())
    return {};
  std::vector<int> out;
  out.reserve(argTypes.size());
  for (size_t i = 0; i < argTypes.size(); ++i) {
    int s = scoreParamMatch(argTypes[i], candidateParamTypes[i],
                            resolvedParamTypes[i], index, modelConvertibility);
    if (s == 0)
      return {};
    out.push_back(s);
  }
  return out;
}

// Compare two per-position score vectors and set flags describing the
// relationship:
//   candidateBetter = exists i where candidate[i] > resolved[i]
//   resolvedBetter  = exists i where resolved[i]  > candidate[i]
// The combination (candidateBetter, resolvedBetter) classifies the pair:
//   (true,  false) → candidate Pareto-dominates   → ADL_Fallback
//   (true,  true ) → incomparable (tied-on-some)  → ADL_Ambiguity
//   (false, true ) → candidate strictly worse     → no diagnostic
//   (false, false) → tied on every position       → ADL_SameScore (opt-in)
void compareScores(const std::vector<int> &resolvedScores,
                   const std::vector<int> &candidateScores,
                   bool &candidateBetter, bool &resolvedBetter) {
  candidateBetter = false;
  resolvedBetter = false;
  for (size_t i = 0; i < resolvedScores.size(); ++i) {
    if (candidateScores[i] > resolvedScores[i])
      candidateBetter = true;
    else if (resolvedScores[i] > candidateScores[i])
      resolvedBetter = true;
  }
}

std::vector<std::string> normalizeAll(const std::vector<std::string> &raw) {
  std::vector<std::string> out;
  out.reserve(raw.size());
  for (const auto &s : raw)
    out.push_back(normalizeTypeForMatching(s));
  return out;
}

template <typename T> void sortUnique(std::vector<T> &v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
}

bool fileIncluded(const TuProbe &probe, uint64_t hash) {
  return std::binary_search(probe.includedFiles.begin(),
                            probe.includedFiles.end(), hash);
}

} // namespace

// ---- TuProbe ---------------------------------------------------------------

void TuProbe::normalize() {
  sortUnique(instantiations);
  sortUnique(includedFiles);
}

uint32_t TuProbe::instantiationKey(llvm::StringRef templateName,
                                   llvm::StringRef args) {
  llvm::SmallString<256> text(templateName);
  text.push_back('|');
  text.append(args);
  return static_cast<uint32_t>(llvm::xxh3_64bits(text));
}

uint64_t TuProbe::fileHash(llvm::StringRef path) {
  return llvm::xxh3_64bits(path);
}

// ---- Candidate classification ----------------------------------------------

AdlCallShape prepareAdlCall(const GlobalIndex &index,
                            const AnalysisOptions &opts,
                            const std::vector<std::string> &resolvedParamTypes,
                            const std::vector<std::string> &argTypes) {
  AdlCallShape call;
  call.resolvedParamTypes = &resolvedParamTypes;
  call.argTypesN = normalizeAll(argTypes);
  call.resolvedParamTypesN = normalizeAll(resolvedParamTypes);
  // The resolved overload's scores — we know Sema picked it, so every
  // position must be at least convertible. The resolved parameter list is
  // both the "candidate" and the "resolved" reference here; the identity
  // shortcut gives each position a score of at least 1. An empty result is
  // an arity the model cannot score (a call with no arguments included).
  call.resolvedScores =
      scoreOverload(call.argTypesN, call.resolvedParamTypesN,
                    call.resolvedParamTypesN, index, opts.modelConvertibility);
  call.viable = !call.resolvedScores.empty();
  return call;
}

AdlCandidateVerdict classifyAdlCandidate(const GlobalIndex &index,
                                         const AnalysisOptions &opts,
                                         const AdlCallShape &call,
                                         const FunctionOverloadEntry &entry) {
  if (!call.viable)
    return AdlCandidateVerdict::None;
  // The same parameter types are the "same" overload even when declared
  // in a different file.
  if (entry.paramTypes == *call.resolvedParamTypes)
    return AdlCandidateVerdict::None;
  // Arity mismatch → cannot apply to this call.
  if (entry.paramTypes.size() != call.argTypesN.size())
    return AdlCandidateVerdict::None;
  // Rank the candidate against the call's actual argument types. An empty
  // score vector means the candidate hit a 0 at some position (the
  // convertibility filter) and is dropped.
  const std::vector<std::string> candidateParamTypesN =
      normalizeAll(entry.paramTypes);
  const std::vector<int> candidateScores =
      scoreOverload(call.argTypesN, call.resolvedParamTypesN,
                    candidateParamTypesN, index, opts.modelConvertibility);
  if (candidateScores.empty())
    return AdlCandidateVerdict::None;

  bool candidateBetter = false, resolvedBetter = false;
  compareScores(call.resolvedScores, candidateScores, candidateBetter,
                resolvedBetter);
  if (!candidateBetter) {
    // Neither Pareto-dominates. A candidate strictly worse somewhere is
    // dropped; one with identical scores is reported only when opted in.
    if (opts.warnSameScore && !resolvedBetter &&
        candidateScores == call.resolvedScores)
      return AdlCandidateVerdict::SameScore;
    return AdlCandidateVerdict::None;
  }
  return resolvedBetter ? AdlCandidateVerdict::Ambiguity
                        : AdlCandidateVerdict::Fallback;
}

// ---- ProbeEvaluator --------------------------------------------------------

ProbeEvaluator::ProbeEvaluator(const GlobalIndex &index,
                               const AnalysisOptions &opts)
    : index_(index), opts_(opts) {
  if (opts.enableSpecializationDiag) {
    index.forEachSpecialization([&](const SpecializationEntry &e) {
      specializations_.emplace_back(
          TuProbe::instantiationKey(e.templateName, e.argsString),
          TuProbe::fileHash(e.headerPath));
    });
    sortUnique(specializations_);
  }
}

bool ProbeEvaluator::callNeedsAnalysis(const TuProbe &probe,
                                       const TuProbe::Call &call) const {
  const auto overloads = index_.findOverloads(call.qualifiedName);
  if (overloads.size() <= 1)
    return false; // no alternative overload exists anywhere
  const AdlCallShape shape = prepareAdlCall(
      index_, opts_, call.resolvedParamTypes, call.argTypes);
  if (!shape.viable)
    return false;
  for (const FunctionOverloadEntry *entry : overloads) {
    if (fileIncluded(probe, TuProbe::fileHash(entry->headerPath)))
      continue;
    if (classifyAdlCandidate(index_, opts_, shape, *entry) !=
        AdlCandidateVerdict::None)
      return true;
  }
  return false;
}

bool ProbeEvaluator::needsAnalysis(const TuProbe &probe) const {
  // Only index-only checks run: the analyzer has nothing to report for any
  // TU, probed or not.
  if (!opts_.enableAdlDiag && !opts_.enableCtadDiag &&
      !opts_.enableSpecializationDiag)
    return false;
  if (!probe.collected)
    return true;
  assert(std::is_sorted(probe.instantiations.begin(),
                        probe.instantiations.end()));
  assert(std::is_sorted(probe.includedFiles.begin(),
                        probe.includedFiles.end()));
  if (opts_.enableAdlDiag)
    for (const TuProbe::Call &call : probe.calls)
      if (callNeedsAnalysis(probe, call))
        return true;
  if (opts_.enableCtadDiag)
    for (const TuProbe::Ctad &ctad : probe.ctads)
      for (const DeductionGuideEntry *guide :
           index_.findDeductionGuides(ctad.templateName))
        if (!fileIncluded(probe, TuProbe::fileHash(guide->headerPath)) &&
            guide->deducedType != ctad.deducedType)
          return true;
  if (opts_.enableSpecializationDiag && !probe.instantiations.empty())
    for (const auto &[key, headerHash] : specializations_)
      if (std::binary_search(probe.instantiations.begin(),
                             probe.instantiations.end(), key) &&
          !fileIncluded(probe, headerHash))
        return true;
  return false;
}

} // namespace vycor

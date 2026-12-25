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

#include "vycor/check/Analyzer.h"
#include "vycor/check/GlobalIndex.h"
#include "vycor/callgraph/Snapshot.h" // FileStamp

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace llvm {
class raw_fd_ostream;
} // namespace llvm

namespace vycor {

class IndexWriteLock;

// ============================================================================
// Check checkpoint journal (--checkpoint <file>)
//
// An append-only, per-TU journal so a killed check run resumes where it
// left off instead of restarting from zero. Two record families mirror the
// two analysis phases:
//
//   - phase-1 records carry the TU's complete GlobalIndex contribution
//     (overloads, deduction guides, coverage properties, type-relation
//     edges), so a resumed run can rebuild the cross-TU index for finished
//     TUs WITHOUT re-parsing them;
//   - phase-2 records carry the TU's diagnostics, stamped with a hash of
//     the whole contributing file set — any phase-1 change anywhere
//     invalidates every phase-2 record, because fragility analysis of one
//     TU depends on declarations from all the others.
//
// Records are validated per-TU against FileStamps (mtime+size, the same
// currency megascope snapshots use), so between-runs source edits
// invalidate exactly the affected records; a record of a parse that did
// not end Indexed never replays (the TU is parsed again), and the phase-2
// validity hash covers each TU's phase-1 outcome. Attempt records written
// BEFORE each parse make repeated fatal deaths (OOM kill, poisoned TU)
// detectable: a TU with kMaxAttempts starts and no completion on record is
// skipped with a warning instead of killing every resume at the same
// place, reported with the outcome its last attempt was journaled with
// (an isolated worker's crash or timeout), else as crashed.
//
// Crash-safety model: each record is length-prefixed and checksummed, and
// the journal is flushed after every append. A record cut short by a kill
// fails the length/checksum check on load; the loader keeps everything
// before it, and open() truncates the file to the end of the last valid
// record before appending, so a torn or damaged record never hides the
// records written after it. (Flush-to-OS survives SIGKILL; only power
// loss can drop tail records, which then simply re-run.) A fresh journal
// is published atomically; an append that fails (full disk) stops
// journaling for the rest of the run instead of aborting it.
//
// Like snapshots, the journal is a cache, never a source of truth: a
// version/fingerprint mismatch or any decode doubt discards it and the
// affected TUs re-run.
// ============================================================================

// Hash of every AnalysisOptions field (plus the enabled organization-check
// names) that changes journal record CONTENT. Stored in the journal header;
// a mismatch discards the whole journal.
uint64_t checkOptionsFingerprint(const AnalysisOptions &opts);

// One TU's complete GlobalIndex contribution in value form — the shared
// payload shape of checkpoint phase-1 records, worker index shards, and
// the parent->worker full-index handoff file.
struct CheckIndexPayload {
  std::vector<FunctionOverloadEntry> overloads;
  std::vector<DeductionGuideEntry> guides;
  std::vector<CoveragePropertyEntry> coverage;
  std::vector<OdrEntry> odrEntries; // populated when enableOdrDiag
  std::vector<AbiLayoutEntry> abiLayouts; // populated when enableAbiLayoutDiag
  // Populated when a noexcept-candidate check is enabled. Left out of the
  // parent->worker handoff file (writeGlobalIndexFile): phase 2 never
  // reads it.
  std::vector<NoexceptFactEntry> noexceptFacts;
  // Collected with the noexcept facts (exception-boundary-escape), and
  // left out of the handoff file like them.
  std::vector<ExceptionBoundaryEntry> exceptionBoundaries;
  // Populated when isa-leak is enabled: profile, TU and function tables
  // plus flat id sightings. Left out of the handoff file like
  // noexceptFacts.
  IsaLeakPayload isaLeak;
  // The enabled fact checks' facts (check/FactCheck.h), one opaque byte
  // string per check and TU. Left out of the handoff file like
  // noexceptFacts.
  std::vector<CheckFacts> checkFacts;
  std::vector<SpecializationEntry> specializations;
  std::vector<DefaultArgEntry> defaultArgs;
  std::vector<StaticInitEntry> staticInits;
  std::vector<FunctionSummaryEntry> functionSummaries;
  std::vector<HeaderStaticEntry> headerStatics;
  std::vector<ExceptionSpecEntry> exceptionSpecs;
  // (derived,base), (toType,fromType), (fromType,toType) — the argument
  // order of the corresponding TypeRelationIndex::add* methods.
  std::vector<std::pair<std::string, std::string>> baseEdges;
  std::vector<std::pair<std::string, std::string>> ctorEdges;
  std::vector<std::pair<std::string, std::string>> convOpEdges;
  // The TU's phase-2 probe (check/TuProbe.h). Not part of a GlobalIndex:
  // capture leaves it empty and applyTo ignores it; the parse that built
  // a worker shard sets it and the reader hands it to the phase-2
  // selection. The journal never stores it (recordPhase1).
  TuProbe probe;

  static CheckIndexPayload capture(const GlobalIndex &shard);
  void applyTo(GlobalIndex &into) const;
};

// Hash of a contributing file set (sorted path|mtime|size triples) — the
// validity key for phase-2 records (see above).
uint64_t checkStampSetHash(const std::vector<FileStamp> &stamps);

// The checksum framing every journal record and shard entry (FNV-1a 32
// over the payload bytes). Public for the fuzz harnesses (fuzz/), which
// reseal mutated records so the decoders behind the check are reached.
uint32_t checkRecordChecksum(const char *data, size_t size);

class CheckCheckpoint {
public:
  static constexpr uint8_t kPhaseIndex = 1;
  static constexpr uint8_t kPhaseAnalyze = 2;
  // Attempts (per phase, per TU, per stamp) after which a TU is considered
  // poisoned and skipped on resume.
  static constexpr unsigned kMaxAttempts = 2;

  // Opens the journal at `path`, creating it if absent. An existing
  // journal whose header (magic/version/fingerprint) doesn't match is
  // discarded and restarted fresh; a corrupt/truncated tail is dropped and
  // everything before it kept. `<path>.lock` is held while the checkpoint
  // is open. Returns nullptr when another run has the journal open
  // (truncating its tail could cut off a record that run is still
  // appending) or the file cannot be opened for appending; the caller
  // should warn and continue without a checkpoint.
  static std::unique_ptr<CheckCheckpoint>
  open(const std::string &path, uint64_t optionsFingerprint);

  ~CheckCheckpoint();
  CheckCheckpoint(const CheckCheckpoint &) = delete;
  CheckCheckpoint &operator=(const CheckCheckpoint &) = delete;

  // ---- queries over the loaded journal -----------------------------------

  // Attempts recorded for (phase, tu) with exactly this stamp since the
  // last completion record for that phase+tu. A changed stamp (edited
  // file) or an intervening completion resets the count to zero. `why`,
  // when non-null, receives the outcome the latest attempt was recorded
  // with (a worker crash or timeout), or nullopt for a bare attempt (an
  // in-process parse that never completed).
  unsigned attempts(uint8_t phase, const std::string &tu,
                    const FileStamp &stamp,
                    std::optional<TuOutcome> *why = nullptr) const;

  // Replays the TU's phase-1 contribution into `into` when a record with a
  // matching stamp exists and that parse was clean; returns false (and
  // touches nothing) otherwise. A TU whose recorded parse failed (partial,
  // skipped) is a miss and is parsed again, so fixing the cause clears the
  // failure — megascope's rule (callgraph/TuOutcome.h). Only the
  // attempts-exhausted skip (attempts()) outlives a failure.
  // `outcome`, when non-null, receives how the recorded parse ended.
  bool replayPhase1(const std::string &tu, const FileStamp &stamp,
                    GlobalIndex &into, TuOutcome *outcome = nullptr) const;

  // Appends the TU's phase-2 diagnostics to `out` when a record with a
  // matching stamp AND matching index-set hash exists and that parse was
  // clean (as replayPhase1).
  bool replayPhase2(const std::string &tu, const FileStamp &stamp,
                    uint64_t indexSetHash, std::vector<Diagnostic> &out,
                    TuOutcome *outcome = nullptr) const;

  // ---- appends (thread-safe; each record flushed before returning) ------

  // `why`, when set, is the outcome that used the attempt up (journaled
  // with it, so a resume that skips the TU reports it the same way).
  void recordAttempt(uint8_t phase, const std::string &tu,
                     const FileStamp &stamp,
                     const std::optional<TuOutcome> &why = std::nullopt);
  // `outcome` is how the parse ended (a TU whose parse reported errors is
  // recorded too, so a resume reports it the same way).
  // The phase-2 probe (check/TuProbe.h) is not journaled, whichever
  // overload records the TU: a record is stamped by the TU's own file
  // alone, and a probe replayed after a header or compile command changed
  // would clear a TU whose fresh phase-2 parse is the one thing that
  // notices. A TU whose phase 1 replays is therefore always analyzed.
  void recordPhase1(const std::string &tu, const FileStamp &stamp,
                    const GlobalIndex &shard,
                    const TuOutcome &outcome = kCleanParse);
  void recordPhase1(const std::string &tu, const FileStamp &stamp,
                    const CheckIndexPayload &payload,
                    const TuOutcome &outcome = kCleanParse);
  void recordPhase2(const std::string &tu, const FileStamp &stamp,
                    uint64_t indexSetHash,
                    const std::vector<Diagnostic> &diags,
                    const TuOutcome &outcome = kCleanParse);

  static const TuOutcome kCleanParse;

private:
  CheckCheckpoint() = default;

  struct Phase1Record {
    FileStamp stamp;
    TuOutcome outcome;
    CheckIndexPayload payload;
  };
  struct Phase2Record {
    FileStamp stamp;
    uint64_t indexSetHash = 0;
    TuOutcome outcome;
    std::vector<Diagnostic> diagnostics;
  };
  // Most-recent attempt tracking; see attempts().
  struct AttemptState {
    FileStamp stamp;
    unsigned count = 0;
    std::optional<TuOutcome> why; // of the latest attempt
  };
  static void countAttempt(AttemptState &state, const FileStamp &stamp,
                           const std::optional<TuOutcome> &why) {
    if (state.stamp == stamp) {
      ++state.count;
    } else {
      state.stamp = stamp;
      state.count = 1;
    }
    state.why = why;
  }

  // Parses the journal byte stream (past the header) into the maps above.
  // Returns the length of the prefix that holds whole, valid records:
  // open() truncates the file there before appending.
  size_t loadRecords(const char *data, size_t size);
  void appendRecord(uint8_t kind, const std::string &payload);

  std::string path_;
  // `<journal>.lock`, held while this checkpoint is open (one run per
  // journal).
  std::unique_ptr<IndexWriteLock> lock_;
  mutable std::mutex mutex_;
  std::unique_ptr<llvm::raw_fd_ostream> out_;

  // Later records win (a TU re-run after a source edit overwrites its
  // earlier entry at load time).
  std::unordered_map<std::string, Phase1Record> phase1_;
  std::unordered_map<std::string, Phase2Record> phase2_;
  // Keyed "phase\0tu".
  std::unordered_map<std::string, AttemptState> attempts_;
};

// ============================================================================
// Worker shard files (check --isolate-workers)
//
// Workers write a complete shard then exit 0; the parent only reads shards
// of cleanly-exited workers, so unlike the journal these are all-or-nothing
// files (any decode problem returns false and the dispatcher retries the
// batch). Per-TU grouping is what lets the parent absorb, order, and — when
// --checkpoint is also set — journal each TU's result exactly like the
// in-process path.
// ============================================================================

// Every shard entry also carries how the TU's parse ended: `outcomes` is
// parallel to `tus` (an entry it does not cover is written as skipped,
// never as clean), and a reader's
// `onOutcome`, when set, is called for each entry before `fn`.
using CheckOutcomeFn =
    std::function<void(const std::string &tu, const TuOutcome &outcome)>;

// Phase-1 index shard: each entry is (tuPath, that TU's contribution).
bool writeCheckIndexShard(
    const std::string &path,
    const std::vector<std::pair<std::string, CheckIndexPayload>> &tus,
    const std::vector<TuOutcome> &outcomes);
bool readCheckIndexShard(
    const std::string &path,
    const std::function<void(const std::string &tu,
                             const CheckIndexPayload &payload)> &fn,
    const CheckOutcomeFn &onOutcome = nullptr);

// Phase-2 diagnostics shard: each entry is (tuPath, its diagnostics).
bool writeCheckDiagShard(
    const std::string &path,
    const std::vector<std::pair<std::string, std::vector<Diagnostic>>> &tus,
    const std::vector<TuOutcome> &outcomes);
bool readCheckDiagShard(
    const std::string &path,
    const std::function<void(const std::string &tu,
                             std::vector<Diagnostic> diags)> &fn,
    const CheckOutcomeFn &onOutcome = nullptr);

// Full merged index, for the parent -> analyze-worker handoff
// (check --analyze-worker --global-index <file>).
bool writeGlobalIndexFile(const std::string &path, const GlobalIndex &index);
bool readGlobalIndexFile(const std::string &path, GlobalIndex &into);

} // namespace vycor

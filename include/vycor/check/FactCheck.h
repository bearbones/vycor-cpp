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

#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace clang {
class ASTContext;
} // namespace clang

namespace vycor {

struct Diagnostic;

// ============================================================================
// Fact checks: whole-program checks made of two functions.
//
//   collect  reads one finished parse and writes what it saw to a
//            FactWriter. Runs in phase 1, in a worker process when
//            workers are isolated.
//   analyze  reads every TU's facts back, in a canonical TU order, and
//            appends its findings. Runs once, in the parent.
//
// The index, the worker shards and the driver carry a check's facts as
// one opaque byte string per TU, so a new check adds a row to
// factChecks() (check/FactCheck.cpp) and no field to the index and no
// change to the shard format. Its facts are private to it: collect and
// analyze share the encoding.
//
// A run with a fact check enabled does not use the --checkpoint journal:
// the journal validates a TU's own file, not its headers or its compile
// command, and a fact read from a stale header would be wrong.
// ============================================================================

// Writes one TU's facts: unsigned varints and strings, each distinct
// string stored once.
class FactWriter {
public:
  void num(uint64_t value);
  void str(llvm::StringRef text);
  // The bytes FactReader takes; the writer is empty afterwards.
  [[nodiscard]] std::string finish();
  [[nodiscard]] bool empty() const noexcept { return body_.empty(); }

private:
  static void put(std::string &out, uint64_t value);
  llvm::StringMap<uint32_t> ids_;
  std::vector<std::string> strings_;
  std::string body_;
};

// Reads what a FactWriter wrote. Any malformed input (a damaged shard)
// clears ok() and yields zeros and empty strings from then on; loops over
// a count check ok() or more().
class FactReader {
public:
  explicit FactReader(llvm::StringRef bytes);
  uint64_t num();
  uint32_t u32();
  // A view into the bytes given to the constructor.
  llvm::StringRef str();
  [[nodiscard]] bool ok() const noexcept { return ok_; }
  // True while well-formed input is left.
  [[nodiscard]] bool more() const noexcept {
    return ok_ && pos_ < bytes_.size();
  }

private:
  llvm::StringRef bytes_;
  size_t pos_ = 0;
  bool ok_ = true;
  std::vector<llvm::StringRef> strings_;
};

// One TU's facts for one check.
struct CheckFacts {
  std::string check;
  std::string tu;
  std::string bytes;
};

// The facts of every enabled fact check. Thread-safe writers; readers run
// after the phase barrier.
class CheckFactStore {
public:
  void add(CheckFacts facts);
  void absorb(const CheckFactStore &other);
  void clear() { facts_.clear(); }
  const std::vector<CheckFacts> &all() const { return facts_; }
  // One check's facts ordered by TU, then content (a file compiled under
  // two commands has two), so an answer does not depend on parse order.
  std::vector<const CheckFacts *> of(llvm::StringRef check) const;

private:
  std::mutex mutex_;
  std::vector<CheckFacts> facts_;
};

// What an analysis reads.
struct FactCheckInput {
  std::vector<const CheckFacts *> tus;
  // Every selected TU parsed without errors. False means a definition, a
  // caller or a writer may be missing: a finding that rests on the
  // absence of one is at most a note.
  bool coverageComplete = true;
};

struct FactCheck {
  const char *name;
  void (*collect)(clang::ASTContext &context, FactWriter &out);
  void (*analyze)(const FactCheckInput &input,
                  std::vector<Diagnostic> &diagnostics);
};

// Every fact check.
const std::vector<FactCheck> &factChecks();
const FactCheck *findFactCheck(llvm::StringRef name);

// Phase 1: runs the named checks' collectors over a finished TU and adds
// what they wrote to `store`.
void collectFactChecks(clang::ASTContext &context,
                       const std::vector<std::string> &names,
                       CheckFactStore &store);

// The index-only pass: runs the named checks' analyses in factChecks()
// order. Findings are Diagnostic::Custom under the check's name, sorted by
// location and message within a check, exact duplicates dropped.
void analyzeFactChecks(const CheckFactStore &store,
                       const std::vector<std::string> &names,
                       bool coverageComplete,
                       std::vector<Diagnostic> &diagnostics);

} // namespace vycor

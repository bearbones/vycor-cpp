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

#include "vycor/check/FactCheck.h"

#include "vycor/check/GlobalIndex.h"
#include "vycor/check/Indexer.h"
#include "vycor/check/InferredFormat.h"
#include "vycor/check/CallbackField.h"
#include "vycor/check/AllocatorMismatch.h"
#include "vycor/check/ErrorPointer.h"
#include "vycor/check/VoidContext.h"

#include "clang/AST/ASTContext.h"
#include "clang/Basic/SourceManager.h"

#include <algorithm>
#include <tuple>

namespace vycor {

// ---------------------------------------------------------------------------
// Encoding: varint string count, each string as varint length + bytes, then
// the body (varints; a string is its index).
// ---------------------------------------------------------------------------

void FactWriter::put(std::string &out, uint64_t value) {
  while (value >= 0x80) {
    out.push_back(static_cast<char>((value & 0x7f) | 0x80));
    value >>= 7;
  }
  out.push_back(static_cast<char>(value));
}

void FactWriter::num(uint64_t value) { put(body_, value); }

void FactWriter::str(llvm::StringRef text) {
  auto [it, added] =
      ids_.try_emplace(text, static_cast<uint32_t>(strings_.size()));
  if (added)
    strings_.push_back(text.str());
  put(body_, it->second);
}

std::string FactWriter::finish() {
  std::string out;
  put(out, strings_.size());
  for (const std::string &s : strings_) {
    put(out, s.size());
    out += s;
  }
  out += body_;
  ids_.clear();
  strings_.clear();
  body_.clear();
  return out;
}

FactReader::FactReader(llvm::StringRef bytes) : bytes_(bytes) {
  const uint64_t count = num();
  // A string takes at least its length byte.
  if (!ok_ || count > bytes_.size()) {
    ok_ = false;
    return;
  }
  strings_.reserve(static_cast<size_t>(count));
  for (uint64_t i = 0; i < count && ok_; ++i) {
    const uint64_t size = num();
    if (!ok_ || size > bytes_.size() - pos_) {
      ok_ = false;
      return;
    }
    strings_.push_back(bytes_.substr(pos_, static_cast<size_t>(size)));
    pos_ += static_cast<size_t>(size);
  }
}

uint64_t FactReader::num() {
  uint64_t value = 0;
  for (unsigned shift = 0; ok_ && shift < 64; shift += 7) {
    if (pos_ >= bytes_.size())
      break;
    const auto byte = static_cast<unsigned char>(bytes_[pos_++]);
    if (shift == 63 && byte > 1)
      break; // more than 64 bits
    value |= static_cast<uint64_t>(byte & 0x7f) << shift;
    if (!(byte & 0x80))
      return value;
  }
  ok_ = false;
  return 0;
}

uint32_t FactReader::u32() {
  const uint64_t value = num();
  if (value > UINT32_MAX) {
    ok_ = false;
    return 0;
  }
  return static_cast<uint32_t>(value);
}

llvm::StringRef FactReader::str() {
  const uint64_t id = num();
  if (!ok_ || id >= strings_.size()) {
    ok_ = false;
    return {};
  }
  return strings_[static_cast<size_t>(id)];
}

// ---------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------

void CheckFactStore::add(CheckFacts facts) {
  std::lock_guard<std::mutex> lock(mutex_);
  facts_.push_back(std::move(facts));
}

void CheckFactStore::absorb(const CheckFactStore &other) {
  std::lock_guard<std::mutex> lock(mutex_);
  facts_.insert(facts_.end(), other.facts_.begin(), other.facts_.end());
}

std::vector<const CheckFacts *>
CheckFactStore::of(llvm::StringRef check) const {
  std::vector<const CheckFacts *> out;
  for (const CheckFacts &facts : facts_)
    if (facts.check == check)
      out.push_back(&facts);
  std::sort(out.begin(), out.end(),
            [](const CheckFacts *a, const CheckFacts *b) {
              return std::tie(a->tu, a->bytes) < std::tie(b->tu, b->bytes);
            });
  return out;
}

// ---------------------------------------------------------------------------
// The checks
// ---------------------------------------------------------------------------

const std::vector<FactCheck> &factChecks() {
  static const std::vector<FactCheck> checks = {
      {"inferred-format-string", collectInferredFormatFacts,
       analyzeInferredFormats},
      {"void-context-type-mismatch", collectVoidContextFacts,
       analyzeVoidContexts},
      {"error-pointer-mismatch", collectErrorPointerFacts,
       analyzeErrorPointers},
      {"allocator-mismatch", collectAllocatorFacts,
       analyzeAllocators},
      {"uninitialized-callback-field", collectCallbackFieldFacts,
       analyzeCallbackFields},
  };
  return checks;
}

const FactCheck *findFactCheck(llvm::StringRef name) {
  for (const FactCheck &check : factChecks())
    if (name == check.name)
      return &check;
  return nullptr;
}

void collectFactChecks(clang::ASTContext &context,
                       const std::vector<std::string> &names,
                       CheckFactStore &store) {
  const clang::SourceManager &sm = context.getSourceManager();
  std::string tu;
  if (auto entry = sm.getFileEntryRefForID(sm.getMainFileID()))
    tu = absoluteFileName(sm, entry->getName());
  for (const std::string &name : names) {
    const FactCheck *check = findFactCheck(name);
    if (!check)
      continue;
    FactWriter out;
    check->collect(context, out);
    if (!out.empty())
      store.add({name, tu, out.finish()});
  }
}

void analyzeFactChecks(const CheckFactStore &store,
                       const std::vector<std::string> &names,
                       bool coverageComplete,
                       std::vector<Diagnostic> &diagnostics) {
  for (const FactCheck &check : factChecks()) {
    if (std::find(names.begin(), names.end(), check.name) == names.end())
      continue;
    FactCheckInput input;
    input.tus = store.of(check.name);
    input.coverageComplete = coverageComplete;
    std::vector<Diagnostic> found;
    check.analyze(input, found);
    for (Diagnostic &diag : found) {
      diag.kind = Diagnostic::Custom;
      diag.checkName = check.name;
    }
    const auto key = [](const Diagnostic &d) {
      return std::tie(d.callLocation, d.message);
    };
    std::stable_sort(found.begin(), found.end(),
                     [&](const Diagnostic &a, const Diagnostic &b) {
                       return key(a) < key(b);
                     });
    found.erase(std::unique(found.begin(), found.end(),
                            [&](const Diagnostic &a, const Diagnostic &b) {
                              return key(a) == key(b);
                            }),
                found.end());
    diagnostics.insert(diagnostics.end(),
                       std::make_move_iterator(found.begin()),
                       std::make_move_iterator(found.end()));
  }
}

} // namespace vycor

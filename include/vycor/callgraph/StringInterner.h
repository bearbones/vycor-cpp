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

#include "llvm/Support/Compiler.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <stdexcept>
#include <vector>

namespace vycor {

class StringInterner {
public:
  using Id = uint32_t;

  StringInterner() = default;

  StringInterner(StringInterner &&other) noexcept {
    std::unique_lock lock(other.mutex_);
    strings_ = std::move(other.strings_);
    index_ = std::move(other.index_);
    other.strings_.clear();
    other.index_.clear();
  }

  StringInterner &operator=(StringInterner &&other) noexcept {
    if (this != &other) {
      std::scoped_lock lock(mutex_, other.mutex_);
      strings_ = std::move(other.strings_);
      index_ = std::move(other.index_);
      other.strings_.clear();
      other.index_.clear();
    }
    return *this;
  }

  StringInterner(const StringInterner &) = delete;
  StringInterner &operator=(const StringInterner &) = delete;

  Id intern(std::string_view s) {
    const auto hash = hashText(s);
    {
      std::shared_lock lock(mutex_);
      // A table installed unindexed is indexed by its first intern, under
      // the write lock below, rather than scanned here on every call.
      const bool unindexed = index_.empty() && !strings_.empty();
      if (!unindexed)
        if (auto id = findLocked(s, hash))
          return *id;
    }
    std::unique_lock lock(mutex_);
    return internLocked(s, hash);
  }

  // A graph registration interns its fields in order under one write lock.
  template <std::size_t N>
  std::array<Id, N> internBatch(const std::array<std::string_view, N> &strings) {
    std::unique_lock lock(mutex_);
    std::array<Id, N> ids;
    for (std::size_t i = 0; i < N; ++i)
      ids[i] = internLocked(strings[i], hashText(strings[i]));
    return ids;
  }

  [[nodiscard]] const std::string &resolve(Id id) const {
    std::shared_lock lock(mutex_);
    return strings_[id];
  }

  [[nodiscard]] std::optional<Id> find(std::string_view s) const {
    std::shared_lock lock(mutex_);
    return findLocked(s, hashText(s));
  }

  [[nodiscard]] size_t size() const noexcept {
    std::shared_lock lock(mutex_);
    return strings_.size();
  }

  /// Visit every interned string in id order: fn(const std::string&) is
  /// called for id 0, 1, 2, ... Snapshot save serializes the table with
  /// this so that a table installed via installStrings reproduces the ids
  /// by position.
  template <typename Fn> void forEachString(Fn fn) const {
    std::shared_lock lock(mutex_);
    for (const auto &s : strings_)
      fn(s);
  }

  /// Bulk-install a string table whose positions become the ids (snapshot
  /// load). Only valid on an empty interner: returns false without
  /// modifying anything when strings have already been interned. Later
  /// intern() calls extend the table normally.
  bool installStrings(std::vector<std::string> strings) {
    std::unique_lock lock(mutex_);
    if (!strings_.empty())
      return false;
    StringInterner installed;
    installed.reserveFor(strings.size());
    // A large table's index does not fit the cache, so the strings are
    // hashed a block at a time and each home bucket is fetched before the
    // block's probes run.
    constexpr size_t kBlock = 16;
    uint32_t hashes[kBlock];
    for (size_t base = 0; base < strings.size(); base += kBlock) {
      const size_t count = std::min(kBlock, strings.size() - base);
      const size_t mask = installed.index_.size() - 1;
      for (size_t i = 0; i < count; ++i) {
        hashes[i] = hashText(strings[base + i]);
        LLVM_PREFETCH(&installed.index_[hashes[i] & mask], 1, 3);
      }
      for (size_t i = 0; i < count; ++i) {
        std::string &s = strings[base + i];
        const size_t pos = installed.findSlot(s, hashes[i]);
        const Id id = static_cast<Id>(installed.strings_.size());
        installed.strings_.push_back(std::move(s));
        if (!installed.index_[pos].hash)
          installed.index_[pos] = {hashes[i], id};
      }
    }
    strings_.swap(installed.strings_);
    index_.swap(installed.index_);
    return true;
  }

  /// Install a string table for reading by id only: positions become the
  /// ids, and resolve, forEachString and size work as after
  /// installStrings, but no hash index is built. For a table whose one
  /// reader copies it into another interner (a shard loaded to be
  /// absorbed). find and intern stay correct on such a table (find scans
  /// it; the first intern builds the index) but are not what it is for.
  /// Only valid on an empty interner, like installStrings.
  bool installStringsUnindexed(std::vector<std::string> strings) {
    std::unique_lock lock(mutex_);
    if (!strings_.empty())
      return false;
    for (auto &s : strings)
      strings_.push_back(std::move(s));
    return true;
  }

  /// Total bytes of interned string payload (excludes container overhead).
  /// For memory diagnostics; O(n).
  size_t payloadBytes() const {
    std::shared_lock lock(mutex_);
    size_t total = 0;
    for (const auto &s : strings_)
      total += s.size();
    return total;
  }

private:
  mutable std::shared_mutex mutex_;
  std::deque<std::string> strings_;
  // The deque owns the text and fixes ID order. Each occupied bucket holds a
  // hash and an ID. Comparing the owned bytes resolves full-hash collisions.
  struct Bucket {
    uint32_t hash = 0;
    Id id = 0;
  };
  std::vector<Bucket> index_;

  static uint32_t hashText(std::string_view text) noexcept {
    const uint32_t hash = static_cast<uint32_t>(std::hash<std::string_view>{}(text));
    return hash ? hash : 1;
  }

  // A nonempty index always has an empty bucket. The returned position
  // contains the matching string or is the first available position.
  size_t findSlot(std::string_view text, uint32_t hash) const noexcept {
    const size_t mask = index_.size() - 1;
    size_t pos = hash & mask;
    while (index_[pos].hash) {
      const Bucket &bucket = index_[pos];
      if (bucket.hash == hash && std::string_view(strings_[bucket.id]) == text)
        break;
      pos = (pos + 1) & mask;
    }
    return pos;
  }

  std::optional<Id> findLocked(std::string_view text, uint32_t hash) const noexcept {
    if (index_.empty()) {
      // No index: an empty interner, or a table installed unindexed.
      for (size_t id = 0; id < strings_.size(); ++id)
        if (std::string_view(strings_[id]) == text)
          return static_cast<Id>(id);
      return std::nullopt;
    }
    const Bucket &bucket = index_[findSlot(text, hash)];
    if (bucket.hash)
      return bucket.id;
    return std::nullopt;
  }

  // Build the index of a table installed without one. The first of two
  // equal strings keeps its id, as in installStrings.
  void indexStrings() {
    reserveFor(strings_.size());
    for (size_t id = 0; id < strings_.size(); ++id) {
      const uint32_t hash = hashText(strings_[id]);
      const size_t pos = findSlot(strings_[id], hash);
      if (!index_[pos].hash)
        index_[pos] = {hash, static_cast<Id>(id)};
    }
  }

  void reserveFor(size_t entries) {
    if (entries <= index_.size() - index_.size() / 4)
      return;
    size_t capacity = index_.empty() ? 16 : index_.size();
    while (entries > capacity - capacity / 4) {
      if (capacity > index_.max_size() / 2)
        throw std::length_error("string index capacity exceeded");
      capacity *= 2;
    }
    std::vector<Bucket> fresh(capacity);
    const size_t mask = capacity - 1;
    for (Bucket bucket : index_) {
      if (!bucket.hash)
        continue;
      size_t pos = bucket.hash & mask;
      while (fresh[pos].hash)
        pos = (pos + 1) & mask;
      fresh[pos] = bucket;
    }
    index_.swap(fresh);
  }

  Id internLocked(std::string_view text, uint32_t hash) {
    size_t pos = 0;
    if (index_.empty() && !strings_.empty())
      indexStrings(); // installed unindexed
    if (!index_.empty()) {
      pos = findSlot(text, hash);
      if (index_[pos].hash)
        return index_[pos].id;
    }
    if (strings_.size() >= index_.size() - index_.size() / 4) {
      reserveFor(strings_.size() + 1);
      pos = findSlot(text, hash);
    }
    const Id id = static_cast<Id>(strings_.size());
    strings_.emplace_back(text);
    index_[pos] = {hash, id};
    return id;
  }
};

} // namespace vycor

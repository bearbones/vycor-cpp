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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace vycor {

// The owner keeps the verified PCH table bytes alive for the indexing call.
class PackedPchRoots {
  const unsigned char *directory_ = nullptr;
  const unsigned char *pages_ = nullptr;
  const unsigned char *keys_ = nullptr;
  uint32_t directorySize_ = 0;
  static uint32_t u16(const unsigned char *p) noexcept {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8);
  }
  static uint32_t u32(const unsigned char *p) noexcept {
    return u16(p) | (u16(p + 2) << 16);
  }

public:
  bool bind(std::string_view data) noexcept {
    *this = {};
    if (data.size() < 20 || data.substr(0, 4) != "RTP1")
      return false;
    const auto *raw = reinterpret_cast<const unsigned char *>(data.data());
    const uint32_t width = u32(raw + 4), dirs = u32(raw + 8);
    const uint32_t pages = u32(raw + 12), keys = u32(raw + 16);
    const uint64_t payload = uint64_t{pages} * 32;
    if (width != 32 || !dirs || dirs > (uint32_t{1} << 27) ||
        pages > UINT16_MAX || keys > UINT16_MAX ||
        uint64_t{20} + uint64_t{dirs} * 2 + payload * 2 + uint64_t{keys} * 8 !=
            data.size())
      return false;
    const auto *dir = raw + 20;
    const auto *cells = dir + size_t{dirs} * 2;
    for (uint32_t i = 0; i < dirs; ++i)
      if (u16(dir + size_t{i} * 2) > pages)
        return false;
    for (size_t i = 0; i < payload; ++i)
      if (u16(cells + i * 2) > keys)
        return false;
    directory_ = dir;
    directorySize_ = dirs;
    pages_ = cells;
    keys_ = cells + payload * 2;
    return true;
  }

  bool contains(uint64_t id, uint32_t location, uint32_t kind) const noexcept {
    if (id >> 32 != 1)
      return false;
    const auto local = static_cast<uint32_t>(id);
    const uint32_t page = local >> 5;
    if (page >= directorySize_)
      return false;
    const uint32_t slot = u16(directory_ + size_t{page} * 2);
    if (!slot)
      return false;
    const uint32_t ref =
        u16(pages_ + (size_t{slot - 1} * 32 + (local & 31)) * 2);
    if (!ref)
      return false;
    const auto *key = keys_ + size_t{ref - 1} * 8;
    return u32(key) == location && u32(key + 4) == kind;
  }
};

// Rows arrive once, in the producer's ascending primary-PCH declaration order.
// Reserve the page directory, payload, and key dictionary before collecting
// them.
class PackedPchEncoder {
  std::vector<uint16_t> directory_, cells_, slots_;
  std::vector<uint64_t> keys_;
  uint32_t previous_ = 0;
  uint32_t highestLocal_;
  size_t registered_ = 0;
  size_t capacity_;
  bool valid_ = true;

  static uint64_t mix(uint64_t value) noexcept {
    value ^= value >> 33;
    value *= UINT64_C(0xff51afd7ed558ccd);
    value ^= value >> 33;
    value *= UINT64_C(0xc4ceb9fe1a85ec53);
    return value ^ (value >> 33);
  }
  uint16_t keyIndex(uint64_t key) {
    const size_t mask = slots_.size() - 1;
    size_t slot = mix(key) & mask;
    while (const uint16_t ref = slots_[slot]) {
      if (keys_[ref - 1] == key)
        return ref;
      slot = (slot + 1) & mask;
    }
    if (keys_.size() == UINT16_MAX)
      return 0;
    keys_.push_back(key);
    return slots_[slot] = static_cast<uint16_t>(keys_.size());
  }
  static void put16(std::vector<uint8_t> &out, uint32_t n) {
    out.push_back(static_cast<uint8_t>(n));
    out.push_back(static_cast<uint8_t>(n >> 8));
  }
  static void put32(std::vector<uint8_t> &out, uint32_t n) {
    put16(out, n);
    put16(out, n >> 16);
  }

public:
  PackedPchEncoder(uint32_t highestLocal, size_t rowCapacity)
      : highestLocal_(highestLocal), capacity_(rowCapacity) {
    if (highestLocal >= (1u << 21) || rowCapacity > size_t{highestLocal} + 1) {
      valid_ = false;
      return;
    }
    const size_t pages = (highestLocal >> 5) + 1;
    directory_.resize(pages);
    cells_.reserve(32 * std::min({pages, rowCapacity, size_t{UINT16_MAX}}));
    const size_t identities = std::min(rowCapacity, size_t{UINT16_MAX});
    keys_.reserve(identities);
    size_t size = 1;
    while (size < identities * 2)
      size *= 2;
    slots_.resize(size);
  }

  bool add(uint64_t gid, uint32_t location, uint32_t kind) {
    const uint32_t local = static_cast<uint32_t>(gid);
    const size_t page = local >> 5;
    if (!valid_ || gid >> 32 != 1 || local > highestLocal_ ||
        (registered_ && local <= previous_) || registered_ == capacity_)
      return valid_ = false;
    if (!directory_[page]) {
      if (cells_.size() / 32 == UINT16_MAX)
        return valid_ = false;
      cells_.resize(cells_.size() + 32);
      directory_[page] = static_cast<uint16_t>(cells_.size() / 32);
    }
    const auto ref = keyIndex((uint64_t{location} << 32) | kind);
    if (!ref)
      return valid_ = false;
    cells_[(size_t{directory_[page]} - 1) * 32 + (local & 31)] = ref;
    previous_ = local;
    ++registered_;
    return true;
  }

  bool finish(std::vector<uint8_t> &bytes) const {
    bytes.clear();
    if (!valid_)
      return false;
    const uint32_t dirs = (previous_ >> 5) + 1;
    bytes.reserve(20 + size_t{dirs} * 2 + cells_.size() * 2 + keys_.size() * 8);
    for (const char c : std::string_view("RTP1"))
      bytes.push_back(static_cast<uint8_t>(c));
    put32(bytes, 32);
    put32(bytes, dirs);
    put32(bytes, static_cast<uint32_t>(cells_.size() / 32));
    put32(bytes, static_cast<uint32_t>(keys_.size()));
    for (size_t i = 0; i < dirs; ++i)
      put16(bytes, directory_[i]);
    for (const auto cell : cells_)
      put16(bytes, cell);
    for (const auto key : keys_) {
      put32(bytes, static_cast<uint32_t>(key >> 32));
      put32(bytes, static_cast<uint32_t>(key));
    }
    return true;
  }
};

} // namespace vycor

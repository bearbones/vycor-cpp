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

#include "vycor/callgraph/Snapshot.h"

#include "vycor/callgraph/AtomicFile.h"
#include "vycor/callgraph/Utf8.h"

#include "llvm/Support/Compiler.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemAlloc.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/xxhash.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace vycor {

namespace {

constexpr char kMagic[4] = {'V', 'Y', 'C', 'S'};

// ----------------------------------------------------------------------------
// v5 layout: id-preserving. Each StringInterner's table is serialized in id
// order and bulk-installed on load, so node/edge/context records can store
// raw u32 interner ids that are valid verbatim in the loaded structures —
// no string hashing per record. The v4 global string pool is gone; strings
// that are not interner-backed (meta, node file/enclosingClass, scope/guard
// set tables — all small sections) are written inline (u32 len + bytes).
// ----------------------------------------------------------------------------

// ----------------------------------------------------------------------------
// Little-endian emit helpers
// ----------------------------------------------------------------------------

/// Append-only output buffer of one section (or the header). Emission
/// writes through an inline capacity check into raw storage; growth is
/// geometric and leaves the new bytes uninitialized.
class ByteSink {
public:
  ByteSink() = default;
  ByteSink(const ByteSink &) = delete;
  ByteSink &operator=(const ByteSink &) = delete;
  ~ByteSink() { std::free(data_); }

  [[nodiscard]] size_t size() const noexcept { return size_; }
  [[nodiscard]] const char *data() const noexcept { return data_; }
  [[nodiscard]] char *data() noexcept { return data_; }

  /// Make room for `n` more bytes, so the appends that follow do not
  /// regrow the buffer.
  void reserve(size_t n) {
    if (capacity_ - size_ < n)
      grow(n);
  }

  /// `n` uninitialized bytes at the end, for the caller to fill.
  char *extend(size_t n) {
    if (LLVM_UNLIKELY(capacity_ - size_ < n))
      grow(n);
    char *p = data_ + size_;
    size_ += n;
    return p;
  }

  void append(const char *p, size_t n) {
    if (n != 0)
      std::memcpy(extend(n), p, n);
  }

private:
  void grow(size_t n) {
    const size_t wanted = std::max<size_t>(
        {size_ + n, capacity_ + capacity_ / 2, size_t(4096)});
    data_ = static_cast<char *>(llvm::safe_realloc(data_, wanted));
    capacity_ = wanted;
  }

  char *data_ = nullptr;
  size_t size_ = 0;
  size_t capacity_ = 0;
};

void putU8(ByteSink &out, uint8_t v) { *out.extend(1) = static_cast<char>(v); }

void putU32(ByteSink &out, uint32_t v) {
  llvm::support::endian::write32le(out.extend(4), v);
}

void putU64(ByteSink &out, uint64_t v) {
  llvm::support::endian::write64le(out.extend(8), v);
}

void putLenStr(ByteSink &out, const std::string &s) {
  putU32(out, static_cast<uint32_t>(s.size()));
  out.append(s.data(), s.size());
}

// ----------------------------------------------------------------------------
// Bounds-checked reader. Any overrun or bad index flips ok to false; callers
// check once at section boundaries and treat failure as a corrupt snapshot.
// Failure is sticky: once ok is false every read returns zero/empty, so a
// count read after an earlier failure (a bad id inside a record, say) can
// never size an allocation from unchecked bytes.
// ----------------------------------------------------------------------------

struct Reader {
  const char *p;
  const char *end;
  bool ok = true;

  /// Whether `n` more bytes can be read (false once the reader failed).
  bool need(uint64_t n) {
    if (!ok || n > static_cast<uint64_t>(end - p)) {
      ok = false;
      return false;
    }
    return true;
  }

  uint8_t u8() {
    if (!need(1))
      return 0;
    return static_cast<uint8_t>(*p++);
  }

  uint32_t u32() {
    if (LLVM_UNLIKELY(!need(4)))
      return 0;
    const uint32_t v = llvm::support::endian::read32le(p);
    p += 4;
    return v;
  }

  uint64_t u64() {
    if (LLVM_UNLIKELY(!need(8)))
      return 0;
    const uint64_t v = llvm::support::endian::read64le(p);
    p += 8;
    return v;
  }

  /// Step over `n` bytes.
  void skip(uint64_t n) {
    if (need(n))
      p += n;
  }

  /// Raw bytes of the given length.
  std::string bytes(uint32_t len) {
    if (!need(len))
      return std::string();
    std::string s(p, p + len);
    p += len;
    return s;
  }

  /// Inline length-prefixed string, as stored.
  std::string lenStr() { return bytes(u32()); }

  /// Length-prefixed index text (Utf8.h): the producers stored nothing
  /// else, so a string that is not UTF-8 is damage and fails the reader
  /// (repairing it could make it equal another stored string). The meta
  /// keeps lenStr's raw bytes (TU paths are stat'ed on warm start).
  std::string text() {
    std::string s = lenStr();
    if (ok && !isValidUtf8(s)) {
      ok = false;
      return std::string();
    }
    return s;
  }

  /// Sanity bound for element counts: a count can never exceed the number
  /// of remaining bytes (every element is at least one byte).
  uint32_t count() {
    uint32_t n = u32();
    if (ok && n > static_cast<uint64_t>(end - p)) {
      ok = false;
      return 0;
    }
    return n;
  }
};

// ----------------------------------------------------------------------------
// Section emitters
// ----------------------------------------------------------------------------

void emitChannelTypeSpec(ByteSink &out, const ChannelTypeSpec &spec) {
  putLenStr(out, spec.qualifiedTypeName);
  putU32(out, static_cast<uint32_t>(spec.produceMethods.size()));
  for (const auto &m : spec.produceMethods)
    putLenStr(out, m);
  putU32(out, static_cast<uint32_t>(spec.consumeMethods.size()));
  for (const auto &m : spec.consumeMethods)
    putLenStr(out, m);
  putLenStr(out, spec.category);
}

ChannelTypeSpec readChannelTypeSpec(Reader &r) {
  ChannelTypeSpec spec;
  spec.qualifiedTypeName = r.lenStr();
  uint32_t n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i)
    spec.produceMethods.push_back(r.lenStr());
  n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i)
    spec.consumeMethods.push_back(r.lenStr());
  spec.category = r.lenStr();
  return spec;
}

void emitMeta(ByteSink &out, const SnapshotMeta &meta) {
  putU32(out, static_cast<uint32_t>(meta.collapsePaths.size()));
  for (const auto &s : meta.collapsePaths)
    putLenStr(out, s);
  putU32(out, static_cast<uint32_t>(meta.lockAllowlist.size()));
  for (const auto &s : meta.lockAllowlist)
    putLenStr(out, s);
  putU8(out, meta.lockBuiltins ? 1 : 0);
  putU32(out, static_cast<uint32_t>(meta.channelTypes.size()));
  for (const auto &spec : meta.channelTypes)
    emitChannelTypeSpec(out, spec);
  putU32(out, static_cast<uint32_t>(meta.files.size()));
  for (const auto &f : meta.files) {
    putLenStr(out, f.path);
    putU64(out, f.mtimeNs);
    putU64(out, f.size);
  }
  putU32(out, static_cast<uint32_t>(meta.entryPoints.size()));
  for (const auto &s : meta.entryPoints)
    putLenStr(out, s);
  // v9: dependency table, then per TU (in meta.files order) its indices.
  putU32(out, static_cast<uint32_t>(meta.deps.size()));
  for (const auto &d : meta.deps) {
    putLenStr(out, d.path);
    putU64(out, d.mtimeNs);
    putU64(out, d.size);
  }
  static const std::vector<uint32_t> kNoDeps;
  for (size_t i = 0; i < meta.files.size(); ++i) {
    const auto &ids = i < meta.tuDeps.size() ? meta.tuDeps[i] : kNoDeps;
    putU32(out, static_cast<uint32_t>(ids.size()));
    for (uint32_t id : ids)
      putU32(out, id);
  }
  // v10: provenance, then per TU (in meta.files order) its fingerprint
  // and outcome. A TU the caller recorded neither for is written as an
  // unknown fingerprint (never matches) and a Skipped outcome.
  putLenStr(out, meta.provenance.analyzer);
  putLenStr(out, meta.provenance.toolchain);
  putLenStr(out, meta.provenance.environment);
  putU64(out, meta.provenance.bakeStartNs);
  static const TuOutcome kNoOutcome;
  for (size_t i = 0; i < meta.files.size(); ++i) {
    putLenStr(out, i < meta.fingerprints.size() ? meta.fingerprints[i]
                                                : std::string());
    const auto &oc = i < meta.outcomes.size() ? meta.outcomes[i] : kNoOutcome;
    putU8(out, static_cast<uint8_t>(oc.status));
    putLenStr(out, oc.detail);
  }
}

bool readMeta(Reader &r, SnapshotMeta &meta) {
  uint32_t n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i)
    meta.collapsePaths.push_back(r.lenStr());
  n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i)
    meta.lockAllowlist.push_back(r.lenStr());
  meta.lockBuiltins = r.u8() != 0;
  n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i)
    meta.channelTypes.push_back(readChannelTypeSpec(r));
  n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i) {
    FileStamp fs;
    fs.path = r.lenStr();
    fs.mtimeNs = r.u64();
    fs.size = r.u64();
    meta.files.push_back(std::move(fs));
  }
  n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i)
    meta.entryPoints.push_back(r.lenStr());
  n = r.count();
  for (uint32_t i = 0; r.ok && i < n; ++i) {
    FileStamp fs;
    fs.path = r.lenStr();
    fs.mtimeNs = r.u64();
    fs.size = r.u64();
    meta.deps.push_back(std::move(fs));
  }
  meta.tuDeps.resize(meta.files.size());
  for (size_t i = 0; r.ok && i < meta.files.size(); ++i) {
    uint32_t m = r.count();
    for (uint32_t j = 0; r.ok && j < m; ++j) {
      uint32_t id = r.u32();
      if (id >= meta.deps.size()) {
        r.ok = false;
        break;
      }
      meta.tuDeps[i].push_back(id);
    }
  }
  meta.provenance.analyzer = r.lenStr();
  meta.provenance.toolchain = r.lenStr();
  meta.provenance.environment = r.lenStr();
  meta.provenance.bakeStartNs = r.u64();
  meta.fingerprints.resize(meta.files.size());
  meta.outcomes.resize(meta.files.size());
  for (size_t i = 0; r.ok && i < meta.files.size(); ++i) {
    meta.fingerprints[i] = r.lenStr();
    uint8_t status = r.u8();
    if (status > static_cast<uint8_t>(TuStatus::TimedOut)) {
      r.ok = false;
      break;
    }
    meta.outcomes[i].status = static_cast<TuStatus>(status);
    meta.outcomes[i].detail = r.lenStr();
  }
  return r.ok;
}

// v8 section table kinds, in file order. The bit a kind maps to in
// IndexSection is 1 << (kind - 1); meta (kind 0) is always present.
constexpr uint8_t kMetaKind = 0;
constexpr uint8_t kGraphKind = 1;
constexpr uint8_t kControlFlowKind = 2;
constexpr uint8_t kChannelsKind = 3;
constexpr uint8_t kReferencesKind = 4;
constexpr uint32_t kSectionKinds = 5;

void emitInternerTable(ByteSink &out, const StringInterner &interner) {
  putU32(out, static_cast<uint32_t>(interner.size()));
  interner.forEachString([&](const std::string &s) { putLenStr(out, s); });
}

/// Read a serialized interner table and bulk-install it into `interner`
/// (which must be freshly constructed, so ids match by position).
bool readInternerTable(Reader &r, StringInterner &interner,
                       bool indexed = true) {
  uint32_t n = r.count();
  std::vector<std::string> table;
  table.reserve(n);
  for (uint32_t i = 0; r.ok && i < n; ++i)
    table.push_back(r.text());
  if (!r.ok)
    return false;
  return indexed ? interner.installStrings(std::move(table))
                 : interner.installStringsUnindexed(std::move(table));
}

const char *sectionName(uint8_t kind) {
  switch (kind) {
  case kMetaKind:
    return "meta";
  case kGraphKind:
    return "graph";
  case kControlFlowKind:
    return "control_flow";
  case kChannelsKind:
    return "channels";
  case kReferencesKind:
    return "references";
  }
  return "unknown";
}

/// v13 integrity checksum of a byte range (header or section): xxh3-64,
/// which runs at memory bandwidth, so verifying a section costs little
/// next to decoding it (docs/index-provenance.md has the measurement).
uint64_t checksumOf(const char *p, uint64_t n) {
  return llvm::xxh3_64bits(
      llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(p), n));
}

/// The fixed header: summary counts and the section table.
struct Header {
  IndexSummary summary;
  struct Range {
    const char *begin = nullptr;
    uint64_t length = 0;
    uint64_t checksum = 0;
    bool present = false;
  } ranges[kSectionKinds];
};

/// Parse and check the header of a snapshot file: magic, format version,
/// header checksum, and a section table with every kind exactly once and
/// inside the file. On failure `error` says what is wrong.
bool parseHeader(const llvm::MemoryBuffer &buf, Header &h,
                 std::string &error) {
  Reader r{buf.getBufferStart(), buf.getBufferEnd()};
  std::string magic = r.bytes(4);
  if (!r.ok || magic != std::string(kMagic, 4)) {
    error = "not a megascope index (bad magic)";
    return false;
  }
  const uint32_t version = r.u32();
  if (!r.ok) {
    error = "truncated header";
    return false;
  }
  if (version != SnapshotIO::kFormatVersion) {
    error = "format version " + std::to_string(version) + ", expected " +
            std::to_string(SnapshotIO::kFormatVersion);
    return false;
  }
  const uint64_t fileSize = buf.getBufferSize();
  if (fileSize < SnapshotIO::kHeaderBytes) {
    error = "truncated header";
    return false;
  }
  const uint64_t covered = SnapshotIO::kHeaderBytes - 8;
  Reader tail{buf.getBufferStart() + covered,
              buf.getBufferStart() + SnapshotIO::kHeaderBytes};
  if (tail.u64() != checksumOf(buf.getBufferStart(), covered)) {
    error = "header checksum mismatch";
    return false;
  }
  h.summary.nodes = r.u64();
  h.summary.edges = r.u64();
  h.summary.callSites = r.u64();
  h.summary.channelSites = r.u64();
  h.summary.symbols = r.u64();
  h.summary.references = r.u64();
  const uint32_t tableCount = r.u32();
  if (tableCount != kSectionKinds) {
    error = "section table has " + std::to_string(tableCount) +
            " entries, expected " + std::to_string(kSectionKinds);
    return false;
  }
  uint64_t end = SnapshotIO::kHeaderBytes;
  for (uint32_t i = 0; i < tableCount; ++i) {
    uint8_t kind = r.u8();
    uint64_t offset = r.u64();
    uint64_t length = r.u64();
    uint64_t checksum = r.u64();
    if (kind >= kSectionKinds || h.ranges[kind].present) {
      error = "section table is malformed";
      return false;
    }
    if (offset < SnapshotIO::kHeaderBytes || offset > fileSize ||
        length > fileSize - offset) {
      error = std::string("section '") + sectionName(kind) +
              "' lies outside the file (truncated?)";
      return false;
    }
    h.ranges[kind] =
        Header::Range{buf.getBufferStart() + offset, length, checksum, true};
    end = std::max(end, offset + length);
  }
  // Sections are written back to back behind the header: anything after
  // the last one is not part of any save.
  if (r.ok && end != fileSize) {
    error = std::to_string(fileSize - end) +
            " trailing byte(s) after the last section";
    return false;
  }
  return r.ok;
}

/// Whether the stored checksum of a section matches its bytes.
bool verifySection(const Header &h, uint8_t kind, std::string &error) {
  const auto &range = h.ranges[kind];
  if (checksumOf(range.begin, range.length) == range.checksum)
    return true;
  error = std::string("section '") + sectionName(kind) +
          "' checksum mismatch (the file is damaged)";
  return false;
}

} // anonymous namespace

// ----------------------------------------------------------------------------
// SnapshotIO
// ----------------------------------------------------------------------------

bool SnapshotIO::save(const std::string &path, const CallGraph &graph,
                      const ControlFlowIndex &cfIndex,
                      const SnapshotMeta &meta, const ChannelIndex &channels,
                      const ReferenceIndex &references, std::string *error,
                      bool durable) {
  using SId = StringInterner::Id;
  // A read-only reference index dropped its contributor lists at load:
  // what it would write could not be refreshed or merged later.
  if (references.readOnly()) {
    if (error)
      *error = "the reference index was loaded read-only and cannot be saved";
    return false;
  }
  // One buffer per v8 section, concatenated behind the header below.
  ByteSink sections[kSectionKinds];

  emitMeta(sections[kMetaKind], meta);

  {
    // Reading private state directly; hold the graph lock for a consistent
    // view (no caller saves while mutating today, but cheap insurance
    // against future callers). Every graph mutator holds this
    // lock too, so the interner cannot grow between the table emit and the
    // record emits below.
    std::lock_guard<std::mutex> lock(graph.mutex_);
    ByteSink &data = sections[kGraphKind];

    emitInternerTable(data, graph.interner_);

    // Nodes keyed by interned usr id, with the display-name id alongside
    // (v6); both strings are recovered from the interner on load and the
    // byName_ index is rebuilt from the pairs. Contributor TU sets are raw
    // ids; nodeContributors_/tuNodes_ are rebuilt from them on load.
    putU32(data, static_cast<uint32_t>(graph.nodes_.size()));
    std::vector<std::pair<SId, const CallGraphNode *>> nodesById;
    nodesById.reserve(graph.nodes_.size());
    for (const auto &[nameId, node] : graph.nodes_)
      nodesById.emplace_back(nameId, &node);
    std::sort(nodesById.begin(), nodesById.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &[nameId, nodePtr] : nodesById) {
      const CallGraphNode &node = *nodePtr;
      putU32(data, nameId);
      // addNode interns every display name, so the lookup cannot miss.
      auto displayId = graph.interner_.find(node.qualifiedName);
      putU32(data, displayId ? *displayId : nameId);
      putLenStr(data, node.file);
      putU32(data, node.line);
      uint8_t flags = (node.isEntryPoint ? 1 : 0) | (node.isVirtual ? 2 : 0) |
                      (node.hasBody ? 4 : 0);
      putU8(data, flags);
      putLenStr(data, node.enclosingClass);
      auto cit = graph.nodeContributors_.find(nameId);
      if (cit == graph.nodeContributors_.end()) {
        putU32(data, 0);
      } else {
        putU32(data, static_cast<uint32_t>(cit->second.size()));
        for (SId tuId : cit->second)
          putU32(data, tuId);
      }
    }

    // Invert tuEdges_ once: edge index -> contributor TU ids (an edge can
    // be registered by several TUs once dedup merges identical edges; a TU
    // may legitimately appear twice — refs counts registrations).
    // Flat: edge i's TU ids are edgeTus[edgeTuStart[i] .. edgeTuStart[i+1]),
    // ascending.
    const size_t edgeSlots = graph.edges_.size();
    std::vector<size_t> edgeTuStart(edgeSlots + 1, 0);
    for (const auto &[tuId, idxs] : graph.tuEdges_)
      for (size_t idx : idxs)
        if (graph.edges_[idx].refs != 0)
          ++edgeTuStart[idx + 1];
    for (size_t i = 0; i < edgeSlots; ++i)
      edgeTuStart[i + 1] += edgeTuStart[i];
    std::vector<uint32_t> edgeTus(edgeTuStart[edgeSlots]);
    {
      std::vector<size_t> fill(edgeTuStart.begin(), edgeTuStart.end() - 1);
      for (const auto &[tuId, idxs] : graph.tuEdges_)
        for (size_t idx : idxs)
          if (graph.edges_[idx].refs != 0)
            edgeTus[fill[idx]++] = tuId;
    }
    for (size_t i = 0; i < edgeSlots; ++i)
      if (edgeTuStart[i + 1] - edgeTuStart[i] > 1)
        std::sort(edgeTus.begin() + edgeTuStart[i],
                  edgeTus.begin() + edgeTuStart[i + 1]);

    // Live edges only (tombstones are dropped; the loaded graph comes back
    // pre-compacted). refs is preserved verbatim: it can exceed the
    // TU-contributor count when untagged addEdge registrations exist.
    putU32(data, static_cast<uint32_t>(graph.liveEdgeCount_));
    for (size_t i = 0; i < graph.edges_.size(); ++i) {
      const auto &se = graph.edges_[i];
      if (se.refs == 0)
        continue;
      using llvm::support::endian::write32le;
      const size_t tuBegin = edgeTuStart[i];
      const size_t tuEnd = edgeTuStart[i + 1];
      char *p = data.extend(27 + (tuEnd - tuBegin) * 4);
      write32le(p, se.caller);
      write32le(p + 4, se.callee);
      write32le(p + 8, se.callSite);
      p[12] = static_cast<char>(se.kind);
      p[13] = static_cast<char>(se.confidence);
      p[14] = static_cast<char>(se.execContext);
      write32le(p + 15, se.indirectionDepth);
      write32le(p + 19, se.refs);
      write32le(p + 23, static_cast<uint32_t>(tuEnd - tuBegin));
      p += 27;
      for (size_t t = tuBegin; t < tuEnd; ++t, p += 4)
        write32le(p, edgeTus[t]);
    }

    // Relationship maps as flat raw-id (a, b) pairs. Reverse maps
    // (overrideBases_, returnedBy_) are rebuilt from the forward pairs on
    // load, so only the forward maps are serialized.
    auto emitVecPairs =
        [&](const std::unordered_map<SId, std::vector<SId>> &map) {
          uint32_t pairCount = 0;
          std::vector<SId> keys;
          keys.reserve(map.size());
          for (const auto &kv : map) {
            pairCount += static_cast<uint32_t>(kv.second.size());
            keys.push_back(kv.first);
          }
          std::sort(keys.begin(), keys.end());
          putU32(data, pairCount);
          for (SId k : keys) {
            for (SId b : map.at(k)) {
              putU32(data, k);
              putU32(data, b);
            }
          }
        };
    auto emitSetPairs = [&](const std::unordered_map<SId, std::set<SId>> &map) {
      uint32_t pairCount = 0;
      std::vector<SId> keys;
      keys.reserve(map.size());
      for (const auto &kv : map) {
        pairCount += static_cast<uint32_t>(kv.second.size());
        keys.push_back(kv.first);
      }
      std::sort(keys.begin(), keys.end());
      putU32(data, pairCount);
      for (SId k : keys) {
        for (SId b : map.at(k)) {
          putU32(data, k);
          putU32(data, b);
        }
      }
    };

    emitVecPairs(graph.derivedClasses_);       // (base, derived)
    emitVecPairs(graph.methodOverrides_);      // (baseMethod, override)
    emitSetPairs(graph.effectiveImplClasses_); // (implMethod, concreteClass)
    emitSetPairs(graph.functionReturns_);      // (func, returnedFunc)
  }

  // Control flow: interner table, set tables in full table order (positions
  // are the stored indices, so no remap exists on load), then per-context
  // raw-id records.
  {
    std::lock_guard<std::mutex> lock(cfIndex.mutex_);
    ByteSink &data = sections[kControlFlowKind];

    // v12: the interner table is length-prefixed so a mapped load can
    // step over it, and each entry's offset (relative to the first
    // entry) is written after the records for random access by id.
    const size_t tableBytesAt = data.size();
    putU32(data, 0);
    const size_t tableStart = data.size();
    putU32(data, static_cast<uint32_t>(cfIndex.interner_.size()));
    const size_t entriesStart = data.size();
    std::vector<uint32_t> stringOffsets;
    std::vector<const std::string *> strings;
    stringOffsets.reserve(cfIndex.interner_.size());
    strings.reserve(cfIndex.interner_.size());
    cfIndex.interner_.forEachString([&](const std::string &s) {
      stringOffsets.push_back(
          static_cast<uint32_t>(data.size() - entriesStart));
      strings.push_back(&s);
      putLenStr(data, s);
    });
    llvm::support::endian::write32le(
        data.data() + tableBytesAt,
        static_cast<uint32_t>(data.size() - tableStart));

    // Scope/guard tables hold plain strings (never interned); they are
    // small, so inline strings are fine. Entry 0 (the seeded empty set) is
    // serialized too.
    putU32(data, static_cast<uint32_t>(cfIndex.scopeSets_.size()));
    for (const auto &set : cfIndex.scopeSets_) {
      putU32(data, static_cast<uint32_t>(set.size()));
      for (const auto &scope : set) {
        putLenStr(data, scope.tryLocation);
        putLenStr(data, scope.enclosingFunction);
        putU32(data, scope.nestingDepth);
        putU32(data, static_cast<uint32_t>(scope.handlers.size()));
        for (const auto &h : scope.handlers) {
          putLenStr(data, h.caughtType);
          putU8(data, h.isCatchAll ? 1 : 0);
          putU8(data, h.rethrows ? 1 : 0);
          putLenStr(data, h.location);
          putLenStr(data, h.bodySummary);
        }
      }
    }

    putU32(data, static_cast<uint32_t>(cfIndex.guardSets_.size()));
    for (const auto &set : cfIndex.guardSets_) {
      putU32(data, static_cast<uint32_t>(set.size()));
      for (const auto &g : set) {
        putLenStr(data, g.conditionText);
        putLenStr(data, g.location);
        putU8(data, g.inTrueBranch ? 1 : 0);
        putU8(data, g.isAssertion ? 1 : 0);
      }
    }

    // RAII locals are already interned: raw id triples + kind.
    putU32(data, static_cast<uint32_t>(cfIndex.raiiSets_.size()));
    for (const auto &set : cfIndex.raiiSets_) {
      putU32(data, static_cast<uint32_t>(set.size()));
      for (const auto &l : set) {
        putU32(data, l.typeName);
        putU32(data, l.varName);
        putU32(data, l.declLocation);
        putU8(data, static_cast<uint8_t>(l.kind));
      }
    }

    // Live contexts only (tombstones dropped; the loaded index comes back
    // pre-compacted), stably sorted by call site id so a mapped reader
    // bisects for a site and the resident form's insertion order within
    // a site is kept. The kNoString tuPath sentinel is written verbatim.
    // Every order here is by an interned id, so a counting sort does it
    // in one pass over the records and one over the ids (the millions
    // of records on a large index made comparison sorts the dominant
    // cost of the save).
    const uint32_t idCount = static_cast<uint32_t>(strings.size());
    auto orderBy = [&](const std::vector<uint32_t> &items, auto keyOf) {
      std::vector<uint32_t> starts(size_t(idCount) + 1, 0);
      for (uint32_t i : items)
        ++starts[size_t(keyOf(i)) + 1];
      for (uint32_t k = 0; k < idCount; ++k)
        starts[size_t(k) + 1] += starts[k];
      std::vector<uint32_t> out(items.size());
      for (uint32_t i : items)
        out[starts[keyOf(i)]++] = i;
      return out;
    };
    std::vector<uint32_t> live;
    live.reserve(cfIndex.liveCount_);
    for (size_t i = 0; i < cfIndex.contexts_.size(); ++i)
      if (cfIndex.contexts_[i].live)
        live.push_back(static_cast<uint32_t>(i));
    const std::vector<uint32_t> order = orderBy(
        live, [&](uint32_t i) { return cfIndex.contexts_[i].site; });
    const uint32_t count = static_cast<uint32_t>(order.size());
    putU32(data, count);
    // The fixed-width tail of the section: the records, then the id
    // arrays (string offsets, sorted ids, two position orders, and two
    // display orders of at most `count` entries behind their counts).
    data.reserve(size_t(count) * ControlFlowIndex::kRecordBytes +
                 (size_t(idCount) * 2 + size_t(count) * 4 + 2) * 4);
    {
      using llvm::support::endian::write32le;
      char *p = data.extend(size_t(count) * ControlFlowIndex::kRecordBytes);
      for (uint32_t i : order) {
        const auto &se = cfIndex.contexts_[i];
        write32le(p, se.caller);
        write32le(p + 4, se.callee);
        write32le(p + 8, se.callerDisplay);
        write32le(p + 12, se.calleeDisplay);
        write32le(p + 16, se.site);
        write32le(p + 20, se.tuPath);
        write32le(p + 24, se.scopeSet);
        write32le(p + 28, se.guardSet);
        write32le(p + 32, se.raiiSet);
        p[36] = static_cast<char>(se.callerNoexcept);
        p[37] = se.insideCatchBlock ? 1 : 0;
        p += ControlFlowIndex::kRecordBytes;
      }
    }
    auto putU32s = [&](const std::vector<uint32_t> &values) {
      char *p = data.extend(values.size() * 4);
      for (uint32_t v : values) {
        llvm::support::endian::write32le(p, v);
        p += 4;
      }
    };

    // The lookup arrays a mapped load reads in place (a mutable load
    // skips them): string offsets, ids in string order, then record
    // positions by caller and by callee — every record under its usr
    // id, and the records whose display id differs under that too.
    putU32s(stringOffsets);
    std::vector<uint32_t> ids(strings.size());
    std::iota(ids.begin(), ids.end(), 0u);
    std::sort(ids.begin(), ids.end(), [&](uint32_t a, uint32_t b) {
      return *strings[a] < *strings[b];
    });
    putU32s(ids);
    using Stored = ControlFlowIndex::StoredContext;
    auto recordAt = [&](uint32_t p) -> const Stored & {
      return cfIndex.contexts_[order[p]];
    };
    std::vector<uint32_t> positions(count);
    std::iota(positions.begin(), positions.end(), 0u);
    putU32s(orderBy(positions, [&](uint32_t p) { return recordAt(p).caller; }));
    putU32s(orderBy(positions, [&](uint32_t p) { return recordAt(p).callee; }));
    auto displayOrder = [&](auto differs, auto keyOf) {
      std::vector<uint32_t> subset;
      for (uint32_t p = 0; p < count; ++p)
        if (differs(recordAt(p)))
          subset.push_back(p);
      return orderBy(subset, keyOf);
    };
    auto callerDisplays = displayOrder(
        [](const Stored &se) { return se.callerDisplay != se.caller; },
        [&](uint32_t p) { return recordAt(p).callerDisplay; });
    putU32(data, static_cast<uint32_t>(callerDisplays.size()));
    putU32s(callerDisplays);
    auto calleeDisplays = displayOrder(
        [](const Stored &se) { return se.calleeDisplay != se.callee; },
        [&](uint32_t p) { return recordAt(p).calleeDisplay; });
    putU32(data, static_cast<uint32_t>(calleeDisplays.size()));
    putU32s(calleeDisplays);
  }

  // Channel index (v7): not interner-backed by design (ChannelIndex.h), so
  // records are plain length-prefixed strings rather than raw ids. Each
  // live site carries its refs count and the list of TU paths currently
  // contributing to it — same shape as CallGraph's edge/tuEdges_
  // serialization — so a loaded ChannelIndex's removeTU keeps working
  // correctly across several contributing TUs after a warm start.
  {
    std::lock_guard<std::mutex> lock(channels.mutex_);
    ByteSink &data = sections[kChannelsKind];

    std::unordered_map<size_t, std::vector<std::string>> siteTus;
    for (const auto &[tuPath, idxs] : channels.byTu_)
      for (size_t idx : idxs)
        if (channels.sites_[idx].refs != 0)
          siteTus[idx].push_back(tuPath);
    for (auto &[idx, tus] : siteTus)
      std::sort(tus.begin(), tus.end());

    putU32(data, static_cast<uint32_t>(channels.liveCount_));
    for (size_t i = 0; i < channels.sites_.size(); ++i) {
      const auto &se = channels.sites_[i];
      if (!se.live)
        continue;
      putLenStr(data, se.site.channelId);
      putLenStr(data, se.site.channelTypeName);
      putLenStr(data, se.site.category);
      putU8(data, static_cast<uint8_t>(se.site.op));
      putLenStr(data, se.site.siteFunctionUsr);
      putLenStr(data, se.site.siteFunctionDisplay);
      putLenStr(data, se.site.callSite);
      putU32(data, se.refs);
      putU32(data, static_cast<uint32_t>(se.site.enclosingGuards.size()));
      for (const auto &g : se.site.enclosingGuards) {
        putLenStr(data, g.conditionText);
        putLenStr(data, g.location);
        putU8(data, g.inTrueBranch ? 1 : 0);
        putU8(data, g.isAssertion ? 1 : 0);
      }
      auto tit = siteTus.find(i);
      if (tit == siteTus.end()) {
        putU32(data, 0);
      } else {
        putU32(data, static_cast<uint32_t>(tit->second.size()));
        for (const auto &tu : tit->second)
          putLenStr(data, tu);
      }
    }
  }

  // References: the index writes itself (canonical bytes; the layout is
  // documented in ReferenceIndex.cpp).
  std::string referenceBytes;
  references.encode(referenceBytes);
  llvm::StringRef payloads[kSectionKinds];
  for (uint32_t kind = 0; kind < kSectionKinds; ++kind)
    payloads[kind] = llvm::StringRef(sections[kind].data(), sections[kind].size());
  payloads[kReferencesKind] = referenceBytes;

  // Assemble the file: header (version, summary counts, section table
  // with a checksum per section, header checksum), then the sections.
  // Published atomically (unique temp file, fsync, rename): a crash or a
  // concurrent writer never leaves a torn or mixed index.
  ByteSink header;
  header.append(kMagic, 4);
  putU32(header, kFormatVersion);
  putU64(header, graph.nodeCount());
  putU64(header, graph.edgeCount());
  putU64(header, cfIndex.size());
  putU64(header, channels.size());
  putU64(header, references.symbolCount());
  putU64(header, references.referenceCount());
  putU32(header, kSectionKinds);
  uint64_t offset = kHeaderBytes;
  for (uint32_t kind = 0; kind < kSectionKinds; ++kind) {
    putU8(header, static_cast<uint8_t>(kind));
    putU64(header, offset);
    putU64(header, payloads[kind].size());
    putU64(header, checksumOf(payloads[kind].data(), payloads[kind].size()));
    offset += payloads[kind].size();
  }
  putU64(header, checksumOf(header.data(), header.size()));
  assert(header.size() == kHeaderBytes);
  return writeFileAtomically(
      path,
      [&](llvm::raw_ostream &os) {
        os.write(header.data(), header.size());
        for (const llvm::StringRef payload : payloads)
          os.write(payload.data(), payload.size());
      },
      error, durable);
}

bool SnapshotIO::verify(const std::string &path, std::string *error) {
  std::string why;
  auto bufOrErr = llvm::MemoryBuffer::getFile(path, /*IsText=*/false,
                                              /*RequiresNullTerminator=*/false);
  if (!bufOrErr) {
    why = bufOrErr.getError().message();
  } else {
    Header h;
    if (parseHeader(**bufOrErr, h, why)) {
      for (uint8_t kind = 0; kind < kSectionKinds; ++kind)
        if (!verifySection(h, kind, why))
          break;
    }
  }
  if (error)
    *error = why;
  return why.empty();
}

std::optional<SnapshotData> SnapshotIO::load(const std::string &path,
                                             SnapshotLoadStats *stats,
                                             LoadMode mode, unsigned needs) {
  using SId = StringInterner::Id;
  using Clock = std::chrono::steady_clock;
  // AbsorbOnly decodes everything a mutable load does (the provenance
  // included) and builds no lookup structure: see LoadMode.
  const bool mutableLoad = mode != LoadMode::ReadOnly;
  const bool absorbOnly = mode == LoadMode::AbsorbOnly;

  const auto loadStart = Clock::now();
  auto bufOrErr = llvm::MemoryBuffer::getFile(path, /*IsText=*/false,
                                              /*RequiresNullTerminator=*/false);
  if (!bufOrErr) {
    if (stats)
      stats->error = bufOrErr.getError().message();
    return std::nullopt;
  }
  // Shared with a mapped control-flow index, which keeps the file mapped.
  std::shared_ptr<llvm::MemoryBuffer> buf = std::move(*bufOrErr);

  Reader r{buf->getBufferStart(), buf->getBufferEnd()};

  // Section accounting: `mark(name)` closes the section that began at the
  // previous mark. Cheap enough to run unconditionally (nine calls).
  const char *sectionStart = r.p;
  auto sectionClock = loadStart;
  auto mark = [&](const char *name) {
    auto now = Clock::now();
    if (stats) {
      SnapshotLoadSection sec;
      sec.name = name;
      sec.bytes = static_cast<uint64_t>(r.p - sectionStart);
      sec.ms = std::chrono::duration<double, std::milli>(now - sectionClock)
                   .count();
      stats->sections.push_back(sec);
    }
    sectionStart = r.p;
    sectionClock = now;
  };
  auto finish = [&]() {
    if (stats) {
      stats->fileBytes = static_cast<uint64_t>(buf->getBufferSize());
      stats->totalMs =
          std::chrono::duration<double, std::milli>(Clock::now() - loadStart)
              .count();
    }
  };
  // The section being decoded, for the failure message.
  const char *current = "header";
  auto fail = [&](const std::string &why) -> std::optional<SnapshotData> {
    if (stats && stats->error.empty())
      stats->error = why;
    finish();
    return std::nullopt;
  };
  auto malformed = [&]() {
    return fail(std::string("section '") + current +
                "' does not decode (the file is damaged or from an "
                "incompatible build)");
  };

  Header header;
  std::string headerError;
  if (!parseHeader(*buf, header, headerError))
    return fail(headerError);

  SnapshotData out;
  out.summary = header.summary;
  const auto &ranges = header.ranges;
  // Each section is checksummed before it is decoded, then decoded
  // through its own bounded Reader, so a record overrunning its section
  // is caught as corruption. Returns why the section is refused (empty
  // when it checks out).
  auto beginSection = [&](uint8_t kind) {
    current = sectionName(kind);
    r = Reader{ranges[kind].begin, ranges[kind].begin + ranges[kind].length};
    sectionStart = r.p;
    sectionClock = Clock::now();
    std::string why;
    if (!verifySection(header, kind, why))
      r.ok = false;
    return why;
  };
  // A section must be consumed exactly; a short read is layout drift.
  auto sectionDone = [&]() {
    if (r.ok && r.p != r.end)
      r.ok = false;
  };
  auto skipSection = [&](const char *name, uint8_t kind) {
    if (stats) {
      SnapshotLoadSection sec;
      sec.name = name;
      sec.bytes = ranges[kind].length;
      sec.skipped = true;
      stats->sections.push_back(sec);
    }
  };

  if (std::string why = beginSection(kMetaKind); !why.empty())
    return fail(why);
  if (!readMeta(r, out.meta)) {
    return malformed();
  }
  sectionDone();
  if (!r.ok) {
    return malformed();
  }
  mark("meta");

  if (needs & kSectionGraph) {
    if (std::string why = beginSection(kGraphKind); !why.empty())
      return fail(why);
    // Graph interner table: installed ids match the saved ids by position, so
    // every raw id below is valid verbatim — no interning per record.
    if (!readInternerTable(r, out.graph.interner_, !absorbOnly)) {
      return malformed();
    }
    mark("graph_interner");

    {
      CallGraph &g = out.graph;
      const uint32_t internedCount = static_cast<uint32_t>(g.interner_.size());
      // Bounds-check a stored graph-interner id (corrupt-input guard).
      auto gid = [&](uint32_t id) {
        if (id >= internedCount)
          r.ok = false;
        return id;
      };

      // Freshly constructed and not yet shared, but keep the mutating-ops-
      // hold-mutex_ discipline while writing private state.
      std::lock_guard<std::mutex> lock(g.mutex_);
      g.readOnly_ = !mutableLoad || absorbOnly;

      // Nodes: direct install, rebuilding nodeContributors_/tuNodes_ from the
      // per-node contributor lists. A read-only load steps over the lists
      // without decoding them (they exist for removeTU/absorb only, and
      // were ~12 us per node — 1.2 s of a 5.3 s load on the 938-TU
      // testbed), so it does not check their ids either: a file whose only
      // damage is there answers queries and fails a mutable load.
      // The per-TU lists of a contributor id, found once per TU: the maps
      // never move a mapped vector.
      std::vector<std::vector<SId> *> tuNodeLists;
      std::vector<std::vector<size_t> *> tuEdgeLists;
      if (mutableLoad) {
        if (!absorbOnly)
          tuNodeLists.assign(internedCount, nullptr);
        tuEdgeLists.assign(internedCount, nullptr);
      }
      auto tuNodesOf = [&](SId tuId) -> std::vector<SId> & {
        if (!tuNodeLists[tuId])
          tuNodeLists[tuId] = &g.tuNodes_[tuId];
        return *tuNodeLists[tuId];
      };
      auto tuEdgesOf = [&](SId tuId) -> std::vector<size_t> & {
        if (!tuEdgeLists[tuId])
          tuEdgeLists[tuId] = &g.tuEdges_[tuId];
        return *tuEdgeLists[tuId];
      };

      // One node's contributor list as read, and the ids it added.
      llvm::SmallVector<SId, 64> contributorIds;
      llvm::SmallVector<SId, 64> newContributors;

      uint32_t nodeCount = r.count();
      g.nodes_.reserve(nodeCount);
      if (mutableLoad)
        g.nodeContributors_.reserve(nodeCount);
      for (uint32_t i = 0; r.ok && i < nodeCount; ++i) {
        SId nameId = gid(r.u32());
        SId displayId = gid(r.u32());
        CallGraphNode node;
        node.file = r.text();
        node.line = r.u32();
        uint8_t flags = r.u8();
        node.isEntryPoint = (flags & 1) != 0;
        node.isVirtual = (flags & 2) != 0;
        node.hasBody = (flags & 4) != 0;
        node.enclosingClass = r.text();
        uint32_t contribCount = r.count();
        if (!r.ok)
          break;
        node.usr = g.interner_.resolve(nameId);
        node.qualifiedName = g.interner_.resolve(displayId);
        // Rebuild the disambiguation index (no extra serialization
        // needed): a usr is listed under its node's display name and
        // nowhere else, which the by-name queries rely on. The writer
        // emits one record per usr, so a second one is damage.
        if (!g.nodes_.emplace(nameId, std::move(node)).second) {
          r.ok = false;
          break;
        }
        if (!absorbOnly)
          g.byName_[displayId].push_back(nameId);
        if (!mutableLoad) {
          r.skip(uint64_t(contribCount) * 4);
          continue;
        }
        if (contribCount == 0)
          continue;
        // The writer emits the ids ascending and unique; a list that is
        // not is put in that order first, so the set is built in one merge
        // whatever the file holds.
        contributorIds.clear();
        bool ascending = true;
        for (uint32_t c = 0; r.ok && c < contribCount; ++c) {
          SId tuId = gid(r.u32());
          if (!r.ok)
            break;
          if (!contributorIds.empty() && tuId <= contributorIds.back())
            ascending = false;
          contributorIds.push_back(tuId);
        }
        if (!r.ok)
          break;
        if (!ascending) {
          std::sort(contributorIds.begin(), contributorIds.end());
          contributorIds.erase(
              std::unique(contributorIds.begin(), contributorIds.end()),
              contributorIds.end());
        }
        newContributors.clear();
        g.nodeContributors_[nameId].insertSorted(contributorIds,
                                                 newContributors);
        if (!absorbOnly)
          for (SId tuId : newContributors)
            tuNodesOf(tuId).push_back(nameId);
      }

      mark("nodes");

      // Edges: direct install (indices are the new deque positions),
      // rebuilding edgeIndex_/outEdges_/inEdges_/tuEdges_ as we go. Saved
      // edges are all live, so refs == 0 marks a corrupt record.
      uint32_t edgeCount = r.count();
      // An edge record is at least 27 bytes, which bounds the table by the
      // bytes present rather than by the count the file claims.
      if (mutableLoad && !absorbOnly)
        g.edgeIndex_.reserve(std::min<uint64_t>(
            edgeCount, static_cast<uint64_t>(r.end - r.p) / 27));
      for (uint32_t i = 0; r.ok && i < edgeCount; ++i) {
        CallGraph::StoredEdge se;
        se.caller = gid(r.u32());
        se.callee = gid(r.u32());
        se.callSite = gid(r.u32());
        se.kind = static_cast<EdgeKind>(r.u8());
        se.confidence = static_cast<Confidence>(r.u8());
        se.execContext = static_cast<ExecutionContext>(r.u8());
        se.indirectionDepth = r.u32();
        se.refs = r.u32();
        uint32_t contribCount = r.count();
        if (se.refs == 0)
          r.ok = false;
        if (!r.ok)
          break;
        size_t idx = g.edges_.size();
        if (mutableLoad && !absorbOnly)
          g.edgeIndex_.try_emplace(CallGraph::keyOf(se), idx);
        g.edges_.push_back(se);
        ++g.liveEdgeCount_;
        if (!mutableLoad) {
          r.skip(uint64_t(contribCount) * 4);
          continue;
        }
        for (uint32_t c = 0; r.ok && c < contribCount; ++c) {
          SId tuId = gid(r.u32());
          if (r.ok)
            tuEdgesOf(tuId).push_back(idx);
        }
      }

      // The adjacency lists, one endpoint id at a time: a counting sort
      // groups the edge indices by id (ascending within an id, which is
      // the stored order), so each list is inserted once at its final
      // size.
      if (r.ok && !absorbOnly) {
        const size_t loaded = g.edges_.size();
        std::vector<uint32_t> start;
        std::vector<uint32_t> grouped(loaded);
        auto buildLists = [&](CallGraph::EdgeLists &lists, auto endpointOf) {
          start.assign(size_t(internedCount) + 1, 0);
          for (const CallGraph::StoredEdge &se : g.edges_)
            ++start[size_t(endpointOf(se)) + 1];
          size_t distinct = 0;
          for (uint32_t id = 0; id < internedCount; ++id) {
            distinct += start[size_t(id) + 1] != 0;
            start[size_t(id) + 1] += start[id];
          }
          for (size_t idx = 0; idx < loaded; ++idx)
            grouped[start[endpointOf(g.edges_[idx])]++] =
                static_cast<uint32_t>(idx);
          lists.reserve(distinct);
          // start[id] is now the end of id's group.
          uint32_t begin = 0;
          for (uint32_t id = 0; id < internedCount; ++id) {
            const uint32_t end = start[id];
            if (end != begin)
              lists[id].assign(grouped.begin() + begin, grouped.begin() + end);
            begin = end;
          }
        };
        buildLists(g.outEdges_,
                   [](const CallGraph::StoredEdge &se) { return se.caller; });
        buildLists(g.inEdges_,
                   [](const CallGraph::StoredEdge &se) { return se.callee; });
      }

      mark("edges");

      // Relationship pairs: direct install into the forward AND reverse maps.
      // Saved data is already deduped (it came out of these same maps), so the
      // linear dedup find the public mutators do is skipped.
      auto readVecPairs =
          [&](std::unordered_map<SId, std::vector<SId>> &fwd,
              std::unordered_map<SId, std::vector<SId>> *rev) {
            uint32_t n = r.count();
            for (uint32_t i = 0; r.ok && i < n; ++i) {
              SId a = gid(r.u32());
              SId b = gid(r.u32());
              if (!r.ok)
                break;
              fwd[a].push_back(b);
              if (rev)
                (*rev)[b].push_back(a);
            }
          };
      readVecPairs(g.derivedClasses_, nullptr);
      readVecPairs(g.methodOverrides_, &g.overrideBases_);
      uint32_t n = r.count();
      for (uint32_t i = 0; r.ok && i < n; ++i) {
        SId impl = gid(r.u32());
        SId cls = gid(r.u32());
        if (r.ok)
          g.effectiveImplClasses_[impl].insert(cls);
      }
      n = r.count();
      for (uint32_t i = 0; r.ok && i < n; ++i) {
        SId fn = gid(r.u32());
        SId ret = gid(r.u32());
        if (!r.ok)
          break;
        g.functionReturns_[fn].insert(ret);
        g.returnedBy_[ret].push_back(fn);
      }
      mark("graph_relations");
    }
    sectionDone();
    if (!r.ok) {
      return malformed();
    }
    out.loaded |= kSectionGraph;
  } else {
    skipSection("graph", kGraphKind);
  }

  if (needs & kSectionControlFlow) {
    if (std::string why = beginSection(kControlFlowKind); !why.empty())
      return fail(why);
    // Control flow: interner, set tables (positions preserved verbatim),
    // then the records. A mutable load installs the interner and inserts
    // every record (no interning, no key building per context); a
    // read-only load leaves both in the mapped file and attaches the
    // record region to the index (ControlFlowIndex::attachMapped).
    const uint32_t tableBytes = r.u32();
    const char *tableStart = r.p;
    const uint32_t stringCount = r.u32();
    const char *strings = r.p;
    if (r.ok && (tableBytes < 4 ||
                 tableBytes > static_cast<uint64_t>(r.end - tableStart)))
      r.ok = false;
    if (mutableLoad) {
      r.p = tableStart;
      if (!r.ok ||
          !readInternerTable(r, out.cfIndex.interner_, !absorbOnly)) {
        return malformed();
      }
      if (r.p != tableStart + tableBytes)
        r.ok = false;
    } else {
      r.p = r.ok ? tableStart + tableBytes : r.p;
    }
    if (!r.ok) {
      return malformed();
    }
    mark("cf_interner");

    {
      ControlFlowIndex &cf = out.cfIndex;
      const uint32_t internedCount = stringCount;
      auto cid = [&](uint32_t id) {
        if (id >= internedCount)
          r.ok = false;
        return id;
      };

      std::lock_guard<std::mutex> lock(cf.mutex_);
      cf.absorbOnly_ = absorbOnly;

      // Set tables were saved in full table order (entry 0 = the seeded empty
      // set), so clear the constructor's seed and refill: stored indices need
      // no remap.
      cf.scopeSets_.clear();
      uint32_t setCount = r.count();
      for (uint32_t i = 0; r.ok && i < setCount; ++i) {
        std::vector<TryCatchScope> set;
        uint32_t tryCount = r.count();
        set.reserve(tryCount);
        for (uint32_t t = 0; r.ok && t < tryCount; ++t) {
          TryCatchScope scope;
          scope.tryLocation = r.text();
          scope.enclosingFunction = r.text();
          scope.nestingDepth = r.u32();
          uint32_t handlerCount = r.count();
          for (uint32_t h = 0; r.ok && h < handlerCount; ++h) {
            CatchHandlerInfo info;
            info.caughtType = r.text();
            info.isCatchAll = r.u8() != 0;
            info.rethrows = r.u8() != 0;
            info.location = r.text();
            info.bodySummary = r.text();
            scope.handlers.push_back(std::move(info));
          }
          set.push_back(std::move(scope));
        }
        cf.scopeSets_.push_back(std::move(set));
      }

      cf.guardSets_.clear();
      setCount = r.count();
      for (uint32_t i = 0; r.ok && i < setCount; ++i) {
        std::vector<ConditionalGuard> set;
        uint32_t guardCount = r.count();
        set.reserve(guardCount);
        for (uint32_t gi = 0; r.ok && gi < guardCount; ++gi) {
          ConditionalGuard guard;
          guard.conditionText = r.text();
          guard.location = r.text();
          guard.inTrueBranch = r.u8() != 0;
          guard.isAssertion = r.u8() != 0;
          set.push_back(std::move(guard));
        }
        cf.guardSets_.push_back(std::move(set));
      }

      cf.raiiSets_.clear();
      setCount = r.count();
      for (uint32_t i = 0; r.ok && i < setCount; ++i) {
        std::vector<ControlFlowIndex::StoredRaiiLocal> set;
        uint32_t raiiCount = r.count();
        set.reserve(raiiCount);
        for (uint32_t l = 0; r.ok && l < raiiCount; ++l) {
          ControlFlowIndex::StoredRaiiLocal local;
          local.typeName = cid(r.u32());
          local.varName = cid(r.u32());
          local.declLocation = cid(r.u32());
          local.kind = static_cast<RaiiKind>(r.u8());
          set.push_back(local);
        }
        cf.raiiSets_.push_back(std::move(set));
      }

      // The empty set must live at index 0 of each table (addCallSiteContext
      // maps empty sets to 0 without a lookup); a snapshot violating that is
      // corrupt.
      if (cf.scopeSets_.empty() || !cf.scopeSets_[0].empty() ||
          cf.guardSets_.empty() || !cf.guardSets_[0].empty() ||
          cf.raiiSets_.empty() || !cf.raiiSets_[0].empty())
        r.ok = false;

      // Rebuild the dedup key maps so post-load addCallSiteContext dedups
      // against the loaded tables (tables are small; the empty entry 0 is
      // never keyed — intern*Set returns 0 for empty sets structurally).
      if (r.ok && mutableLoad && !absorbOnly) {
        for (uint32_t i = 1; i < cf.scopeSets_.size(); ++i)
          cf.scopeSetIds_.emplace(
              ControlFlowIndex::scopeSetKey(cf.scopeSets_[i]), i);
        for (uint32_t i = 1; i < cf.guardSets_.size(); ++i)
          cf.guardSetIds_.emplace(
              ControlFlowIndex::guardSetKey(cf.guardSets_[i]), i);
        for (uint32_t i = 1; i < cf.raiiSets_.size(); ++i)
          cf.raiiSetIds_.emplace(ControlFlowIndex::raiiSetKey(cf.raiiSets_[i]),
                                 i);
      }

      mark("cf_set_tables");

      if (!mutableLoad) {
        if (r.ok && !cf.attachMapped(buf, strings, tableBytes - 4, stringCount,
                                     r.p, r.end))
          r.ok = false;
        mark("cf_contexts");
      }
      uint32_t ctxCount = mutableLoad ? r.count() : 0;
      // A spelling often identifies one context. Many sites share a caller
      // or callee, so size those tables by the names encountered.
      if (!absorbOnly)
        cf.bySite_.reserve(ctxCount);
      for (uint32_t i = 0; r.ok && i < ctxCount; ++i) {
        SId caller = cid(r.u32());
        SId callee = cid(r.u32());
        SId callerDisplay = cid(r.u32());
        SId calleeDisplay = cid(r.u32());
        SId site = cid(r.u32());
        SId tuPath = r.u32();
        if (tuPath != ControlFlowIndex::kNoString)
          cid(tuPath);
        uint32_t scopeSet = r.u32();
        uint32_t guardSet = r.u32();
        uint32_t raiiSet = r.u32();
        auto noexceptSpec = static_cast<NoexceptSpec>(r.u8());
        bool insideCatch = r.u8() != 0;
        if (scopeSet >= cf.scopeSets_.size() ||
            guardSet >= cf.guardSets_.size() || raiiSet >= cf.raiiSets_.size())
          r.ok = false;
        if (!r.ok)
          break;
        if (absorbOnly) {
          // The records alone: absorb reads them in order and nothing else.
          cf.contexts_.push_back(ControlFlowIndex::StoredContext{
              caller, callee, callerDisplay, calleeDisplay, site, tuPath,
              scopeSet, guardSet, raiiSet, noexceptSpec, insideCatch,
              /*live=*/true});
          ++cf.liveCount_;
          continue;
        }
        cf.insertStored(caller, callee, callerDisplay, calleeDisplay, site,
                        tuPath, scopeSet, guardSet, raiiSet, noexceptSpec,
                        insideCatch, /*trackTu=*/mutableLoad);
      }
      if (mutableLoad) {
        // Step over the lookup arrays only a mapped load reads.
        auto skipU32s = [&](uint64_t n) {
          if (r.ok && n * 4 > static_cast<uint64_t>(r.end - r.p))
            r.ok = false;
          if (r.ok)
            r.p += n * 4;
        };
        skipU32s(2 * static_cast<uint64_t>(stringCount));
        skipU32s(2 * static_cast<uint64_t>(ctxCount));
        skipU32s(r.count());
        skipU32s(r.count());
        mark("cf_contexts");
      }
    }
    sectionDone();
    if (!r.ok) {
      return malformed();
    }
    out.loaded |= kSectionControlFlow;
  } else {
    skipSection("control_flow", kControlFlowKind);
  }

  if (needs & kSectionChannels) {
    if (std::string why = beginSection(kChannelsKind); !why.empty())
      return fail(why);
    {
      ChannelIndex &ch = out.channels;
      std::lock_guard<std::mutex> lock(ch.mutex_);
      uint32_t count = r.count();
      for (uint32_t i = 0; r.ok && i < count; ++i) {
        ChannelSite site;
        site.channelId = r.text();
        site.channelTypeName = r.text();
        site.category = r.text();
        site.op = static_cast<ChannelOperation>(r.u8());
        site.siteFunctionUsr = r.text();
        site.siteFunctionDisplay = r.text();
        site.callSite = r.text();
        uint32_t refs = r.u32();
        uint32_t guardCount = r.count();
        for (uint32_t g = 0; r.ok && g < guardCount; ++g) {
          ConditionalGuard guard;
          guard.conditionText = r.text();
          guard.location = r.text();
          guard.inTrueBranch = r.u8() != 0;
          guard.isAssertion = r.u8() != 0;
          site.enclosingGuards.push_back(std::move(guard));
        }
        uint32_t tuCount = r.count();
        std::vector<std::string> tus;
        tus.reserve(tuCount);
        for (uint32_t t = 0; r.ok && t < tuCount; ++t)
          tus.push_back(r.text());
        // Every recorded TU is one registration: a site cannot have
        // fewer registrations than contributors.
        if (!r.ok || refs == 0 || refs < tus.size()) {
          r.ok = false;
          break;
        }
        site.tuPath = tus.empty() ? std::string() : tus.front();

        size_t idx = ch.sites_.size();
        ChannelIndex::SiteKey key{site.channelId, site.callSite,
                                  site.siteFunctionUsr, site.op};
        std::string channelId = site.channelId;
        std::string callSiteStr = site.callSite;
        std::string funcUsr = site.siteFunctionUsr;
        std::string funcDisplay = site.siteFunctionDisplay;
        bool differentDisplay = funcDisplay != funcUsr;
        ch.sites_.push_back(
            ChannelIndex::StoredSite{std::move(site), refs, true});
        ch.index_.emplace(key, idx);
        ch.byChannel_[channelId].push_back(idx);
        ch.bySite_[callSiteStr].push_back(idx);
        ch.byFunctionUsr_[funcUsr].push_back(idx);
        if (differentDisplay)
          ch.byFunctionDisplay_[funcDisplay].push_back(idx);
        if (mutableLoad)
          for (const auto &tu : tus)
            ch.byTu_[tu].push_back(idx);
        ++ch.liveCount_;
      }
      mark("channels");
    }
    sectionDone();
    out.loaded |= kSectionChannels;
  } else {
    skipSection("channels", kChannelsKind);
  }
  if (!r.ok)
    return malformed();

  if (needs & kSectionReferences) {
    if (std::string why = beginSection(kReferencesKind); !why.empty())
      return fail(why);
    if (!out.references.decode(r.p, r.end, !mutableLoad))
      return malformed();
    r.p = r.end;
    mark("references");
    sectionDone();
    out.loaded |= kSectionReferences;
  } else {
    skipSection("references", kReferencesKind);
  }

  if (!r.ok)
    return malformed();
  finish();
  return out;
}

std::vector<FileStamp>
SnapshotIO::stampFiles(const std::vector<std::string> &files) {
  std::vector<FileStamp> stamps;
  stamps.reserve(files.size());
  for (const auto &f : files) {
    FileStamp fs;
    fs.path = f;
    llvm::sys::fs::file_status st;
    if (!llvm::sys::fs::status(f, st)) {
      fs.mtimeNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              st.getLastModificationTime().time_since_epoch())
              .count());
      fs.size = st.getSize();
    }
    stamps.push_back(std::move(fs));
  }
  return stamps;
}

namespace {

constexpr uint64_t kNsPerSecond = 1000000000ull;

/// A recorded dependency stamp (the frontend's whole-second mtime) matches
/// the file as it is now when the sizes agree and the current mtime falls
/// in that second.
/// A recorded stamp with mtime 0 was marked unstable (markUnstableStamps)
/// or never taken; it matches nothing.
bool sameParsedVersion(const FileStamp &recorded, const FileStamp &now) {
  return recorded.mtimeNs != 0 && recorded.size == now.size &&
         recorded.mtimeNs == now.mtimeNs - now.mtimeNs % kNsPerSecond;
}

bool sameTuVersion(const FileStamp &recorded, const FileStamp &now) {
  return recorded.mtimeNs != 0 && recorded == now;
}

} // anonymous namespace

const char *tuStatusName(TuStatus status) {
  switch (status) {
  case TuStatus::Indexed:
    return "indexed";
  case TuStatus::Partial:
    return "partial";
  case TuStatus::Crashed:
    return "crashed";
  case TuStatus::Poisoned:
    return "poisoned";
  case TuStatus::Skipped:
    return "skipped";
  case TuStatus::TimedOut:
    return "timeout";
  }
  return "skipped";
}

IndexCoverage coverageOf(const SnapshotMeta &meta) {
  IndexCoverage c;
  c.requested = meta.files.size();
  for (size_t i = 0; i < meta.files.size(); ++i) {
    TuStatus s = i < meta.outcomes.size() ? meta.outcomes[i].status
                                          : TuStatus::Skipped;
    if (s == TuStatus::Indexed)
      ++c.indexed;
    else if (s == TuStatus::Partial)
      ++c.partial;
    else
      ++c.failed;
  }
  return c;
}

std::vector<bool>
SnapshotIO::dirtyTUs(const SnapshotMeta &meta,
                     const std::vector<FileStamp> &current,
                     const std::vector<std::string> *fingerprints,
                     DirtyReport *report) {
  std::unordered_map<std::string, size_t> recorded;
  recorded.reserve(meta.files.size());
  for (size_t i = 0; i < meta.files.size(); ++i)
    recorded[meta.files[i].path] = i;

  // Stat every dependency once, not once per includer.
  std::vector<std::string> depPaths;
  depPaths.reserve(meta.deps.size());
  for (const auto &d : meta.deps)
    depPaths.push_back(d.path);
  auto depsNow = stampFiles(depPaths);
  std::vector<bool> depChanged(meta.deps.size(), false);
  for (size_t i = 0; i < meta.deps.size(); ++i)
    depChanged[i] = !sameParsedVersion(meta.deps[i], depsNow[i]);

  std::vector<bool> dirty(current.size(), false);
  DirtyReport why;
  why.reasons.assign(current.size(), DirtyReason::Clean);
  why.detail.assign(current.size(), std::string());
  auto stampText = [](const FileStamp &fs) {
    if (fs.mtimeNs == 0)
      return std::string("unstable or absent");
    return "mtime " + std::to_string(fs.mtimeNs / kNsPerSecond) + "." +
           std::to_string(fs.mtimeNs % kNsPerSecond) + " size " +
           std::to_string(fs.size);
  };
  for (size_t i = 0; i < current.size(); ++i) {
    auto it = recorded.find(current[i].path);
    if (it == recorded.end()) {
      dirty[i] = true;
      why.reasons[i] = DirtyReason::Stamp;
      why.detail[i] = "not recorded in the index";
      continue;
    }
    if (!sameTuVersion(meta.files[it->second], current[i])) {
      dirty[i] = true;
      why.reasons[i] = DirtyReason::Stamp;
      why.detail[i] = "own stamp changed (recorded " +
                      stampText(meta.files[it->second]) + ", now " +
                      stampText(current[i]) + ")";
      continue;
    }
    const size_t r = it->second;
    // A fingerprint the meta does not carry counts as changed: the TU was
    // baked under inputs nobody recorded.
    if (fingerprints && (r >= meta.fingerprints.size() ||
                         i >= fingerprints->size() ||
                         meta.fingerprints[r] != (*fingerprints)[i])) {
      dirty[i] = true;
      why.reasons[i] = DirtyReason::Inputs;
      why.detail[i] = "compile inputs changed (fingerprint differs)";
      ++why.viaInputs;
      continue;
    }
    if (r < meta.tuDeps.size()) {
      for (uint32_t id : meta.tuDeps[r]) {
        if (id < depChanged.size() && depChanged[id]) {
          dirty[i] = true;
          why.reasons[i] = DirtyReason::Deps;
          why.detail[i] = "opened file changed: " + meta.deps[id].path +
                          " (recorded " + stampText(meta.deps[id]) +
                          ", now " + stampText(depsNow[id]) + ")";
          ++why.viaDeps;
          break;
        }
      }
      if (dirty[i])
        continue;
    }
    // Retry anything but a clean parse. A meta with no outcome column at
    // all (built in memory, never through recordOutcomes) has nothing to
    // retry; a saved one always carries the column.
    if (!meta.outcomes.empty() &&
        (r >= meta.outcomes.size() ||
         meta.outcomes[r].status != TuStatus::Indexed)) {
      dirty[i] = true;
      why.reasons[i] = DirtyReason::Retry;
      why.detail[i] = "last parse did not end indexed";
      ++why.retried;
    }
  }
  if (report)
    *report = std::move(why);
  return dirty;
}

size_t SnapshotIO::markUnstableStamps(SnapshotMeta &meta,
                                      uint64_t bakeStartNs) {
  // Whole seconds: the dependency stamps are whole seconds already, and a
  // TU stamped in the bake's first second on a coarse filesystem has the
  // same exposure.
  const uint64_t bakeSecondNs = bakeStartNs - bakeStartNs % kNsPerSecond;
  size_t marked = 0;
  auto mark = [&](FileStamp &fs) {
    if (fs.mtimeNs != 0 && fs.mtimeNs >= bakeSecondNs) {
      fs.mtimeNs = 0;
      ++marked;
    }
  };
  for (auto &fs : meta.files)
    mark(fs);
  for (auto &fs : meta.deps)
    mark(fs);
  return marked;
}

TuDependencies SnapshotIO::dependenciesOf(const SnapshotMeta &meta) {
  TuDependencies out;
  for (size_t i = 0; i < meta.files.size() && i < meta.tuDeps.size(); ++i) {
    auto &list = out[meta.files[i].path];
    for (uint32_t id : meta.tuDeps[i])
      if (id < meta.deps.size())
        list.push_back(meta.deps[id]);
  }
  return out;
}

void SnapshotIO::recordDependencies(SnapshotMeta &meta,
                                    const TuDependencies &deps) {
  meta.deps.clear();
  meta.tuDeps.assign(meta.files.size(), {});
  std::unordered_map<std::string, uint32_t> ids;
  for (size_t i = 0; i < meta.files.size(); ++i) {
    auto it = deps.find(meta.files[i].path);
    if (it == deps.end())
      continue;
    for (const auto &d : it->second) {
      auto [pos, inserted] =
          ids.emplace(d.path, static_cast<uint32_t>(meta.deps.size()));
      if (inserted) {
        meta.deps.push_back(d);
      } else {
        // Two parses saw different versions: keep the older stamp so the
        // TU that parsed it is dirtied by the newer file.
        FileStamp &kept = meta.deps[pos->second];
        if (d.mtimeNs < kept.mtimeNs)
          kept = d;
      }
      meta.tuDeps[i].push_back(pos->second);
    }
  }
}

std::string
SnapshotIO::unpublishableBake(const std::vector<std::string> &requested,
                              const TuOutcomes &outcomes) {
  if (requested.empty())
    return std::string();
  size_t missing = 0;
  std::string firstDetail;
  for (const auto &tu : requested) {
    auto it = outcomes.find(tu);
    if (it == outcomes.end()) {
      ++missing;
      continue;
    }
    if (it->second.status != TuStatus::Skipped)
      return std::string();
    if (firstDetail.empty())
      firstDetail = it->second.detail;
  }
  std::string why = "the bake parsed none of the " +
                    std::to_string(requested.size()) + " selected TU(s) (";
  if (missing == requested.size())
    why += "no TU reported an outcome";
  else
    why += std::to_string(requested.size() - missing) + " skipped" +
           (firstDetail.empty() ? std::string() : ": " + firstDetail) +
           (missing ? ", " + std::to_string(missing) + " without an outcome"
                    : std::string());
  return why + ")";
}

TuOutcomes SnapshotIO::outcomesOf(const SnapshotMeta &meta) {
  TuOutcomes out;
  for (size_t i = 0; i < meta.files.size() && i < meta.outcomes.size(); ++i)
    out[meta.files[i].path] = meta.outcomes[i];
  return out;
}

void SnapshotIO::recordOutcomes(SnapshotMeta &meta,
                                const TuOutcomes &outcomes) {
  meta.outcomes.assign(meta.files.size(), TuOutcome{});
  for (size_t i = 0; i < meta.files.size(); ++i) {
    auto it = outcomes.find(meta.files[i].path);
    if (it != outcomes.end())
      meta.outcomes[i] = it->second;
    else
      meta.outcomes[i] = TuOutcome{TuStatus::Skipped, "no outcome recorded"};
  }
}

std::optional<SnapshotData>
SnapshotIO::merge(const std::vector<std::string> &inputPaths,
                  const MergeOptions &options, std::string *error) {
  auto fail = [&](std::string msg) -> std::optional<SnapshotData> {
    if (error)
      *error = std::move(msg);
    return std::nullopt;
  };
  if (inputPaths.empty())
    return fail("no input snapshots specified");

  SnapshotData out;
  bool haveConfig = false;
  std::string configSource;
  bool firstShard = true;
  std::unordered_set<std::string> seenTus;
  std::unordered_set<std::string> seenEntryPoints;
  TuDependencies mergedDeps;
  TuOutcomes mergedOutcomes;
  uint64_t maxBakeStartNs = 0;

  auto cannotLoad = [&](const std::string &path, const std::string &why) {
    return fail("cannot load '" + path + "': " +
                (why.empty() ? std::string("missing or unreadable file")
                             : why));
  };
  for (const auto &path : inputPaths) {
    // The meta section first: which TUs the shard holds decides how much
    // of it has to be decoded.
    SnapshotLoadStats loadStats;
    auto snap = SnapshotIO::load(path, &loadStats, LoadMode::ReadOnly, 0);
    if (!snap)
      return cannotLoad(path, loadStats.error);

    if (!haveConfig) {
      out.meta.collapsePaths = snap->meta.collapsePaths;
      out.meta.lockAllowlist = snap->meta.lockAllowlist;
      out.meta.lockBuiltins = snap->meta.lockBuiltins;
      out.meta.channelTypes = snap->meta.channelTypes;
      out.meta.provenance = snap->meta.provenance;
      maxBakeStartNs = snap->meta.provenance.bakeStartNs;
      haveConfig = true;
      configSource = path;
    } else {
      const bool cfgMatches =
          snap->meta.collapsePaths == out.meta.collapsePaths &&
          snap->meta.lockAllowlist == out.meta.lockAllowlist &&
          snap->meta.lockBuiltins == out.meta.lockBuiltins &&
          snap->meta.channelTypes == out.meta.channelTypes;
      if (!cfgMatches && !options.allowMismatch) {
        return fail("build configuration mismatch between '" + configSource +
                    "' and '" + path + "' (pass --allow-mismatch to force)");
      }
      const bool envMatches =
          out.meta.provenance.environment.empty() ||
          snap->meta.provenance.environment.empty() ||
          snap->meta.provenance.environment == out.meta.provenance.environment;
      if (!envMatches && !options.allowMismatch) {
        return fail("bake environment mismatch between '" + configSource +
                    "' (" + out.meta.provenance.environment + ") and '" + path +
                    "' (" + snap->meta.provenance.environment +
                    ") (pass --allow-mismatch to force)");
      }
      if (out.meta.provenance.analyzer.empty() &&
          !snap->meta.provenance.analyzer.empty())
        out.meta.provenance.analyzer = snap->meta.provenance.analyzer;
      if (out.meta.provenance.toolchain.empty() &&
          !snap->meta.provenance.toolchain.empty())
        out.meta.provenance.toolchain = snap->meta.provenance.toolchain;
      if (out.meta.provenance.environment.empty() &&
          !snap->meta.provenance.environment.empty())
        out.meta.provenance.environment = snap->meta.provenance.environment;
      maxBakeStartNs =
          std::max(maxBakeStartNs, snap->meta.provenance.bakeStartNs);
    }

    if (options.entryPoints.empty()) {
      for (const auto &ep : snap->meta.entryPoints)
        if (seenEntryPoints.insert(ep).second)
          out.meta.entryPoints.push_back(ep);
    }

    const TuDependencies snapDeps = SnapshotIO::dependenciesOf(snap->meta);
    const TuOutcomes snapOutcomes = SnapshotIO::outcomesOf(snap->meta);
    std::vector<std::string> overlapping;
    size_t newTusInShard = 0;
    for (size_t i = 0; i < snap->meta.files.size(); ++i) {
      const FileStamp &fs = snap->meta.files[i];
      if (!seenTus.insert(fs.path).second) {
        overlapping.push_back(fs.path);
        continue;
      }
      ++newTusInShard;
      out.meta.files.push_back(fs);
      out.meta.fingerprints.push_back(
          i < snap->meta.fingerprints.size() ? snap->meta.fingerprints[i]
                                             : std::string());
      if (auto dit = snapDeps.find(fs.path); dit != snapDeps.end())
        mergedDeps[fs.path] = dit->second;
      if (auto oit = snapOutcomes.find(fs.path); oit != snapOutcomes.end())
        mergedOutcomes[fs.path] = oit->second;
    }

    // If every TU recorded in this snapshot was already merged from an
    // earlier snapshot (e.g. a diamond dependency in a build graph), skip
    // absorbing its indexes so edges, contexts, and channel sites are
    // never double-counted.
    // Nothing of it is merged, so its sections are not decoded; their
    // checksums are verified, so a file damaged on disk still fails the
    // merge.
    if (!snap->meta.files.empty() && newTusInShard == 0) {
      std::string why;
      if (!SnapshotIO::verify(path, &why))
        return cannotLoad(path, why);
      continue;
    }

    // The first shard becomes the result and a shard that repeats a TU
    // has that TU removed first: both need the full mutable form. Every
    // other shard is only read by absorb.
    const bool becomesResult = firstShard && overlapping.empty();
    const LoadMode mode = becomesResult || !overlapping.empty()
                              ? LoadMode::Mutable
                              : LoadMode::AbsorbOnly;
    SnapshotLoadStats fullStats;
    auto full = SnapshotIO::load(path, &fullStats, mode, kSectionAll);
    if (!full)
      return cannotLoad(path, fullStats.error);
    // The TU bookkeeping above came from the first read of the file.
    const auto sameFiles = [](const std::vector<FileStamp> &a,
                              const std::vector<FileStamp> &b) {
      return a.size() == b.size() &&
             std::equal(a.begin(), a.end(), b.begin(),
                        [](const FileStamp &x, const FileStamp &y) {
                          return x.path == y.path;
                        });
    };
    if (!sameFiles(full->meta.files, snap->meta.files))
      return cannotLoad(path, "the file changed while it was being merged");

    if (!overlapping.empty()) {
      full->graph.removeTUs(overlapping);
      full->cfIndex.removeTUs(overlapping);
      full->channels.removeTUs(overlapping);
      full->references.removeTUs(overlapping);
    }

    if (becomesResult) {
      out.graph = std::move(full->graph);
      out.cfIndex = std::move(full->cfIndex);
      out.channels = std::move(full->channels);
      out.references = std::move(full->references);
    } else {
      out.graph.absorb(full->graph);
      out.cfIndex.absorb(full->cfIndex);
      out.channels.absorb(full->channels);
      out.references.absorb(full->references);
    }
    firstShard = false;
  }

  SnapshotIO::recordDependencies(out.meta, mergedDeps);
  if (!out.meta.files.empty())
    SnapshotIO::recordOutcomes(out.meta, mergedOutcomes);
  if (!options.entryPoints.empty()) {
    for (const auto &ep : options.entryPoints)
      if (seenEntryPoints.insert(ep).second)
        out.meta.entryPoints.push_back(ep);
  }
  out.meta.provenance.bakeStartNs = maxBakeStartNs;
  out.summary.nodes = out.graph.nodeCount();
  out.summary.edges = out.graph.edgeCount();
  out.summary.callSites = out.cfIndex.size();
  out.summary.channelSites = out.channels.size();
  out.summary.symbols = out.references.symbolCount();
  out.summary.references = out.references.referenceCount();
  out.loaded = kSectionAll;
  if (error)
    error->clear();
  return out;
}

} // namespace vycor

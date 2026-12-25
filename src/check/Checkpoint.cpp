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

#include "vycor/check/Checkpoint.h"

#include "vycor/Version.h"
#include "vycor/callgraph/AtomicFile.h"
#include "vycor/ext/Extensions.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstring>

namespace vycor {

namespace {

// Journal header: magic, format version, options fingerprint. A bumped
// version or fingerprint mismatch discards the journal (it is a cache).
constexpr char kMagic[4] = {'V', 'Y', 'C', 'J'};
// v2: CheckIndexPayload gained odrEntries. v3: specializations.
// v4: defaultArgs. v5: staticInits. v6: functionSummaries.
// v7: headerStatics. v8: exceptionSpecs. v9: phase records carry the
// TU's parse outcome; diagnostics carry entities. v10: diagnostics carry
// their enclosing scope; an attempt record may carry the outcome that
// used it up (a worker crash or timeout). v11: odrEntries carry tuPath,
// specializations carry resolutionSummary, functionSummaries carry
// unguardedCallSites & uncaughtThrowSite, diagnostics carry file.
// v12: computed ABI record layouts. v13: the could-be-internal
// Diagnostic kinds renumber Custom. v14: noexcept facts; diagnostics
// carry rank; three more Diagnostic kinds precede Custom. v15: isa-leak
// codegen profiles and emitted functions; IsaLeak_Divergent and
// IsaLeak_Inlined precede Custom. v16: noexcept facts carry reasons and
// keep a refuted function's Exit callees; exception-boundary entries.
// v17: the unsynchronized-shared-global Diagnostic kinds renumber Custom.
// v18: the lock-order-inversion Diagnostic kinds renumber Custom.
// v19: staticInits carry calledUsrs. v20: a phase-1 contribution ends with
// the probe field of the index payload (always "not collected" here).
// v21: the index payload carries the fact checks' facts (always none here).
constexpr uint32_t kVersion = 21;
constexpr size_t kHeaderSize = 4 + 4 + 8;

constexpr uint8_t kKindAttempt = 1;
constexpr uint8_t kKindPhase1 = 2;
constexpr uint8_t kKindPhase2 = 3;

uint32_t fnv32(const char *data, size_t size) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < size; ++i) {
    h ^= static_cast<unsigned char>(data[i]);
    h *= 16777619u;
  }
  return h;
}

uint64_t fnv64(const char *data, size_t size, uint64_t seed) {
  uint64_t h = seed;
  for (size_t i = 0; i < size; ++i) {
    h ^= static_cast<unsigned char>(data[i]);
    h *= 1099511628211ull;
  }
  return h;
}
constexpr uint64_t kFnv64Seed = 14695981039346656037ull;

// ---- little-endian writers into a std::string buffer ----------------------

void putU8(std::string &b, uint8_t v) { b.push_back(static_cast<char>(v)); }

void putU32(std::string &b, uint32_t v) {
  for (int i = 0; i < 4; ++i)
    b.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

void putU64(std::string &b, uint64_t v) {
  for (int i = 0; i < 8; ++i)
    b.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

void putStr(std::string &b, const std::string &s) {
  putU32(b, static_cast<uint32_t>(s.size()));
  b.append(s);
}

// ---- bounds-checked reader -------------------------------------------------

struct Reader {
  const char *data;
  size_t size;
  size_t pos = 0;
  bool ok = true;

  bool need(size_t n) {
    if (!ok || size - pos < n) {
      ok = false;
      return false;
    }
    return true;
  }
  uint8_t u8() {
    if (!need(1))
      return 0;
    return static_cast<uint8_t>(data[pos++]);
  }
  uint32_t u32() {
    if (!need(4))
      return 0;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
      v |= static_cast<uint32_t>(static_cast<unsigned char>(data[pos++]))
           << (8 * i);
    return v;
  }
  uint64_t u64() {
    if (!need(8))
      return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
      v |= static_cast<uint64_t>(static_cast<unsigned char>(data[pos++]))
           << (8 * i);
    return v;
  }
  std::string str() {
    uint32_t n = u32();
    if (!need(n))
      return {};
    std::string s(data + pos, n);
    pos += n;
    return s;
  }
};

std::string attemptKey(uint8_t phase, const std::string &tu) {
  std::string key(1, static_cast<char>(phase));
  key.push_back('\0');
  key.append(tu);
  return key;
}

void putStamp(std::string &b, const FileStamp &stamp) {
  putU64(b, stamp.mtimeNs);
  putU64(b, stamp.size);
}

void putStringPairs(
    std::string &b, const std::vector<std::pair<std::string, std::string>> &v) {
  putU32(b, static_cast<uint32_t>(v.size()));
  for (const auto &p : v) {
    putStr(b, p.first);
    putStr(b, p.second);
  }
}

std::vector<std::pair<std::string, std::string>> readStringPairs(Reader &r) {
  std::vector<std::pair<std::string, std::string>> v;
  uint32_t n = r.u32();
  for (uint32_t i = 0; i < n && r.ok; ++i) {
    auto a = r.str();
    auto b = r.str();
    v.emplace_back(std::move(a), std::move(b));
  }
  return v;
}

void putReasons(std::string &b, uint8_t reasons, const std::string &site,
                const std::string &function) {
  putU8(b, reasons);
  putStr(b, site);
  putStr(b, function);
}

void readReasons(Reader &r, uint8_t &reasons, std::string &site,
                 std::string &function) {
  reasons = r.u8();
  site = r.str();
  function = r.str();
}

// One (key, bits) pair per callee, so the two lists cannot decode to
// different lengths. A hand-built entry with too few bits writes the most
// constraining value, as addNoexceptFacts would have stored.
void putCallees(std::string &b, const std::vector<std::string> &callees,
                const std::vector<uint8_t> &bits) {
  putU32(b, static_cast<uint32_t>(callees.size()));
  for (size_t i = 0; i < callees.size(); ++i) {
    putStr(b, callees[i]);
    putU8(b, i < bits.size()
                 ? bits[i]
                 : static_cast<uint8_t>(NoexceptFactEntry::AllCalleeBits));
  }
}

void readCallees(Reader &r, std::vector<std::string> &callees,
                 std::vector<uint8_t> &bits) {
  uint32_t n = r.u32();
  for (uint32_t k = 0; k < n && r.ok; ++k) {
    callees.push_back(r.str());
    bits.push_back(r.u8());
  }
}

} // namespace

// ---------------------------------------------------------------------------
// Fingerprints
// ---------------------------------------------------------------------------

uint64_t checkOptionsFingerprint(const AnalysisOptions &opts) {
  // The tool version is part of the identity: record payloads carry raw
  // Diagnostic::Kind values (and entry field layouts) that are only
  // meaningful to the binary revision that wrote them. A checkpoint is a
  // kill-recovery artifact, not a long-term cache — cross-version reuse
  // isn't worth the mislabeled-replay risk.
  std::string canon = VYCOR_VERSION_STRING;
  canon += "|v1|ws=";
  canon += opts.warnSameScore ? '1' : '0';
  canon += "|mc=";
  canon += opts.modelConvertibility ? '1' : '0';
  // ODR collection changes phase-1 record content (odrEntries present or
  // absent), so it is part of the journal identity.
  canon += "|abi=";
  canon += opts.enableAbiLayoutDiag ? '1' : '0';
  // Any of the three turns phase-1 fact collection on; which of them is on
  // decides what the index-only pass reports.
  canon += "|nxc=";
  canon += opts.enableNoexceptCandidateDiag ? '1' : '0';
  canon += opts.enableNoexceptCandidateMoveDiag ? '1' : '0';
  canon += opts.enableNoexceptCandidateVirtualDiag ? '1' : '0';
  canon += opts.enableExceptionBoundaryDiag ? '1' : '0';
  canon += "|isa=";
  canon += opts.enableIsaLeakDiag ? '1' : '0';
  for (const auto &name : opts.factChecks) {
    canon += '+';
    canon += name;
  }
  canon += "|odr=";
  canon += opts.enableOdrDiag ? '1' : '0';
  // These change phase-2 diagnostic content.
  canon += "|adl=";
  canon += opts.enableAdlDiag ? '1' : '0';
  canon += "|ctad=";
  canon += opts.enableCtadDiag ? '1' : '0';
  canon += "|spec=";
  canon += opts.enableSpecializationDiag ? '1' : '0';
  canon += "|defarg=";
  canon += opts.enableDefaultArgDiag ? '1' : '0';
  canon += "|sinit=";
  canon += opts.enableStaticInitOrderDiag ? '1' : '0';
  canon += "|xesc=";
  canon += opts.enableExceptionEscapeDiag ? '1' : '0';
  canon += "|xescloc=";
  canon += opts.includeCallSiteLocations ? '1' : '0';
  canon += "|hsd=";
  canon += opts.enableHeaderStaticDiag ? '1' : '0';
  canon += "|xsd=";
  canon += opts.enableExceptionSpecDiag ? '1' : '0';
  canon += "|callback-under-lock=";
  canon += opts.enableCallbackUnderLockDiag ? '1' : '0';
  canon += "|abs=";
  canon += opts.absolutePaths ? '1' : '0';
  // A run that parses every TU twice must not replay the empty phase-2
  // records an eliding run wrote for the TUs it cleared.
  canon += "|elide=";
  canon += opts.elideSecondParse ? '1' : '0';
  canon += "|root=";
  canon += opts.projectRoot;
  // Organization checks change phase-2 record content; the enabled set
  // (registered minus disabled) is part of the identity.
  std::vector<std::string> names;
  for (const auto &check :
       ExtensionRegistry::instance().createChecks(opts.disabledChecks))
    names.push_back(check->name());
  std::sort(names.begin(), names.end());
  canon += "|checks=";
  for (const auto &n : names) {
    canon += n;
    canon += ',';
  }
  return fnv64(canon.data(), canon.size(), kFnv64Seed);
}

// ---------------------------------------------------------------------------
// CheckIndexPayload
// ---------------------------------------------------------------------------

CheckIndexPayload CheckIndexPayload::capture(const GlobalIndex &shard) {
  CheckIndexPayload p;
  shard.forEachOverload(
      [&](const FunctionOverloadEntry &e) { p.overloads.push_back(e); });
  shard.forEachDeductionGuide(
      [&](const DeductionGuideEntry &e) { p.guides.push_back(e); });
  shard.forEachCoverageProperty(
      [&](const CoveragePropertyEntry &e) { p.coverage.push_back(e); });
  shard.forEachOdrEntry([&](const OdrEntry &e) { p.odrEntries.push_back(e); });
  shard.forEachAbiLayout(
      [&](const AbiLayoutEntry &e) { p.abiLayouts.push_back(e); });
  p.noexceptFacts.reserve(shard.noexceptFactCount());
  shard.forEachNoexceptFact(
      [&](const NoexceptFactEntry &e) { p.noexceptFacts.push_back(e); });
  p.exceptionBoundaries.reserve(shard.exceptionBoundaryCount());
  shard.forEachExceptionBoundary([&](const ExceptionBoundaryEntry &e) {
    p.exceptionBoundaries.push_back(e);
  });
  shard.isaLeakFacts().capture(p.isaLeak);
  p.checkFacts = shard.checkFacts().all();
  shard.forEachSpecialization(
      [&](const SpecializationEntry &e) { p.specializations.push_back(e); });
  shard.forEachDefaultArg(
      [&](const DefaultArgEntry &e) { p.defaultArgs.push_back(e); });
  shard.forEachStaticInit(
      [&](const StaticInitEntry &e) { p.staticInits.push_back(e); });
  shard.forEachFunctionSummary([&](const FunctionSummaryEntry &e) {
    p.functionSummaries.push_back(e);
  });
  shard.forEachHeaderStatic(
      [&](const HeaderStaticEntry &e) { p.headerStatics.push_back(e); });
  shard.forEachExceptionSpec(
      [&](const ExceptionSpecEntry &e) { p.exceptionSpecs.push_back(e); });
  const auto &types = shard.typeRelations();
  types.forEachBase([&](const std::string &d, const std::string &b) {
    p.baseEdges.emplace_back(d, b);
  });
  types.forEachCtorEdge([&](const std::string &to, const std::string &from) {
    p.ctorEdges.emplace_back(to, from);
  });
  types.forEachConvOpEdge([&](const std::string &from, const std::string &to) {
    p.convOpEdges.emplace_back(from, to);
  });
  return p;
}

void CheckIndexPayload::applyTo(GlobalIndex &into) const {
  for (const auto &e : overloads)
    into.addFunctionOverload(e);
  for (const auto &e : guides)
    into.addDeductionGuide(e);
  for (const auto &e : coverage)
    into.addCoverageProperty(e);
  for (const auto &e : odrEntries)
    into.addOdrEntry(e);
  for (const auto &e : abiLayouts)
    into.addAbiLayout(e);
  if (!noexceptFacts.empty())
    into.addNoexceptFacts(std::vector<NoexceptFactEntry>(noexceptFacts));
  if (!exceptionBoundaries.empty())
    into.addExceptionBoundaries(
        std::vector<ExceptionBoundaryEntry>(exceptionBoundaries));
  if (!isaLeak.empty())
    into.mutableIsaLeakFacts().apply(isaLeak);
  for (const auto &e : checkFacts)
    into.mutableCheckFacts().add(e);
  for (const auto &e : specializations)
    into.addSpecialization(e);
  for (const auto &e : defaultArgs)
    into.addDefaultArg(e);
  for (const auto &e : staticInits)
    into.addStaticInit(e);
  for (const auto &e : functionSummaries)
    into.addFunctionSummary(e);
  for (const auto &e : headerStatics)
    into.addHeaderStatic(e);
  for (const auto &e : exceptionSpecs)
    into.addExceptionSpec(e);
  auto &types = into.mutableTypeRelations();
  for (const auto &p : baseEdges)
    types.addBase(p.first, p.second);
  for (const auto &p : ctorEdges)
    types.addCtorEdge(p.first, p.second);
  for (const auto &p : convOpEdges)
    types.addConvOpEdge(p.first, p.second);
}

uint32_t checkRecordChecksum(const char *data, size_t size) {
  return fnv32(data, size);
}

uint64_t checkStampSetHash(const std::vector<FileStamp> &stamps) {
  std::vector<std::string> keys;
  keys.reserve(stamps.size());
  for (const auto &s : stamps)
    keys.push_back(s.path + "|" + std::to_string(s.mtimeNs) + "|" +
                   std::to_string(s.size));
  std::sort(keys.begin(), keys.end());
  uint64_t h = kFnv64Seed;
  for (const auto &k : keys) {
    h = fnv64(k.data(), k.size(), h);
    h = fnv64("\n", 1, h);
  }
  return h;
}

// ---------------------------------------------------------------------------
// Payload wire form (shared by journal records and worker shard files)
// ---------------------------------------------------------------------------

namespace {

// The phase-2 probe (check/TuProbe.h): a flag, then the call facts, the
// CTAD facts, the instantiation keys and the file hashes.
void putStrings(std::string &out, const std::vector<std::string> &strings) {
  putU32(out, static_cast<uint32_t>(strings.size()));
  for (const std::string &s : strings)
    putStr(out, s);
}

void readStrings(Reader &r, std::vector<std::string> &strings) {
  uint32_t n = r.u32();
  for (uint32_t i = 0; i < n && r.ok; ++i)
    strings.push_back(r.str());
}

void encodeProbe(std::string &out, const TuProbe &probe) {
  putU8(out, probe.collected ? 1 : 0);
  if (!probe.collected)
    return;
  putU32(out, static_cast<uint32_t>(probe.calls.size()));
  for (const TuProbe::Call &call : probe.calls) {
    putStr(out, call.qualifiedName);
    putStrings(out, call.resolvedParamTypes);
    putStrings(out, call.argTypes);
  }
  putU32(out, static_cast<uint32_t>(probe.ctads.size()));
  for (const TuProbe::Ctad &ctad : probe.ctads) {
    putStr(out, ctad.templateName);
    putStr(out, ctad.deducedType);
  }
  putU32(out, static_cast<uint32_t>(probe.instantiations.size()));
  for (uint32_t key : probe.instantiations)
    putU32(out, key);
  putU32(out, static_cast<uint32_t>(probe.includedFiles.size()));
  for (uint64_t hash : probe.includedFiles)
    putU64(out, hash);
}

bool decodeProbe(Reader &r, TuProbe &probe) {
  probe = TuProbe();
  const uint8_t collected = r.u8();
  if (!r.ok || collected > 1) {
    r.ok = false;
    return false;
  }
  if (!collected)
    return true;
  probe.collected = true;
  uint32_t nCalls = r.u32();
  for (uint32_t i = 0; i < nCalls && r.ok; ++i) {
    TuProbe::Call call;
    call.qualifiedName = r.str();
    readStrings(r, call.resolvedParamTypes);
    readStrings(r, call.argTypes);
    probe.calls.push_back(std::move(call));
  }
  uint32_t nCtads = r.u32();
  for (uint32_t i = 0; i < nCtads && r.ok; ++i) {
    TuProbe::Ctad ctad;
    ctad.templateName = r.str();
    ctad.deducedType = r.str();
    probe.ctads.push_back(std::move(ctad));
  }
  uint32_t nKeys = r.u32();
  for (uint32_t i = 0; i < nKeys && r.ok; ++i)
    probe.instantiations.push_back(r.u32());
  uint32_t nFiles = r.u32();
  for (uint32_t i = 0; i < nFiles && r.ok; ++i)
    probe.includedFiles.push_back(r.u64());
  // The evaluator searches both lists: whatever order the bytes hold,
  // they are ascending afterwards.
  probe.normalize();
  return r.ok;
}

// `withProbe` false writes the payload as one whose probe was never
// collected (the journal's form: see CheckCheckpoint::recordPhase1).
void encodeIndexPayload(std::string &out, const CheckIndexPayload &p,
                        bool withProbe = true) {
  putU32(out, static_cast<uint32_t>(p.overloads.size()));
  for (const auto &e : p.overloads) {
    putStr(out, e.qualifiedName);
    putStr(out, e.headerPath);
    putU32(out, static_cast<uint32_t>(e.paramTypes.size()));
    for (const auto &t : e.paramTypes)
      putStr(out, t);
    putStr(out, e.returnType);
    putU32(out, e.sourceLine);
  }
  putU32(out, static_cast<uint32_t>(p.guides.size()));
  for (const auto &e : p.guides) {
    putStr(out, e.templateName);
    putStr(out, e.headerPath);
    putU32(out, static_cast<uint32_t>(e.paramTypes.size()));
    for (const auto &t : e.paramTypes)
      putStr(out, t);
    putStr(out, e.deducedType);
    putU32(out, e.sourceLine);
  }
  putU32(out, static_cast<uint32_t>(p.coverage.size()));
  for (const auto &e : p.coverage) {
    putStr(out, e.qualifiedName);
    putStr(out, e.headerPath);
    putU32(out, e.sourceLine);
    putStr(out, e.enclosingClass);
    putU32(out, static_cast<uint32_t>(static_cast<int32_t>(e.gvaLinkage)));
    uint8_t flags = 0;
    flags |= e.isInlined ? 0x01 : 0;
    flags |= e.isConstexpr ? 0x02 : 0;
    flags |= e.isDefaulted ? 0x04 : 0;
    flags |= e.isTrivial ? 0x08 : 0;
    flags |= e.isVirtual ? 0x10 : 0;
    flags |= e.isStaticMethod ? 0x20 : 0;
    flags |= e.isImplicitlyInstantiable ? 0x40 : 0;
    putU8(out, flags);
    putU32(out, static_cast<uint32_t>(static_cast<int32_t>(e.templatedKind)));
    putU32(out, static_cast<uint32_t>(static_cast<int32_t>(e.storageClass)));
    putU32(out, static_cast<uint32_t>(static_cast<int32_t>(e.formalLinkage)));
    putU32(out, e.bodyStmtCount);
    putStr(out, e.signature);
  }
  putStringPairs(out, p.baseEdges);
  putStringPairs(out, p.ctorEdges);
  putStringPairs(out, p.convOpEdges);
  putU32(out, static_cast<uint32_t>(p.odrEntries.size()));
  for (const auto &e : p.odrEntries) {
    putStr(out, e.qualifiedName);
    putStr(out, e.signature);
    putU8(out, e.isClass ? 1 : 0);
    putStr(out, e.enclosingClass);
    putStr(out, e.filePath);
    putU32(out, e.line);
    putU64(out, e.odrHash);
    putStr(out, e.tuPath);
  }
  putU32(out, static_cast<uint32_t>(p.specializations.size()));
  for (const auto &e : p.specializations) {
    putStr(out, e.templateName);
    putStr(out, e.argsString);
    putStr(out, e.headerPath);
    putU32(out, e.line);
    putStr(out, e.resolutionSummary);
  }
  putU32(out, static_cast<uint32_t>(p.defaultArgs.size()));
  for (const auto &e : p.defaultArgs) {
    putStr(out, e.qualifiedName);
    putStr(out, e.signature);
    putU32(out, e.paramIndex);
    putStr(out, e.paramName);
    putStr(out, e.defaultText);
    putStr(out, e.filePath);
    putU32(out, e.line);
  }
  putU32(out, static_cast<uint32_t>(p.staticInits.size()));
  for (const auto &e : p.staticInits) {
    putStr(out, e.qualifiedName);
    putStr(out, e.filePath);
    putU32(out, e.line);
    uint8_t flags = 0;
    flags |= e.dynamicInit ? 0x01 : 0;
    flags |= e.isConstructorFn ? 0x02 : 0;
    putU8(out, flags);
    putU32(out, static_cast<uint32_t>(e.referencedGlobals.size()));
    for (const auto &g : e.referencedGlobals)
      putStr(out, g);
    putU32(out, static_cast<uint32_t>(e.calledFunctions.size()));
    for (const auto &f : e.calledFunctions)
      putStr(out, f);
    putStringPairs(out, e.calledUsrs);
  }
  putU32(out, static_cast<uint32_t>(p.functionSummaries.size()));
  for (const auto &e : p.functionSummaries) {
    putStr(out, e.qualifiedName);
    putStr(out, e.filePath);
    putU32(out, e.line);
    uint8_t flags = 0;
    flags |= e.isNoexcept ? 0x01 : 0;
    flags |= e.hasUncaughtThrow ? 0x02 : 0;
    putU8(out, flags);
    auto putList = [&](const std::vector<std::string> &list) {
      putU32(out, static_cast<uint32_t>(list.size()));
      for (const auto &item : list)
        putStr(out, item);
    };
    putList(e.calledFunctions);
    putList(e.unguardedCalls);
    putStringPairs(out, e.unguardedCallSites);
    putStr(out, e.uncaughtThrowSite);
    putList(e.referencedGlobals);
  }
  putU32(out, static_cast<uint32_t>(p.headerStatics.size()));
  for (const auto &e : p.headerStatics) {
    putStr(out, e.name);
    putStr(out, e.filePath);
    putU32(out, e.line);
    putU8(out, e.isConst ? 1 : 0);
    putU32(out, static_cast<uint32_t>(e.tuPaths.size()));
    for (const auto &tu : e.tuPaths)
      putStr(out, tu);
  }
  putU32(out, static_cast<uint32_t>(p.exceptionSpecs.size()));
  for (const auto &e : p.exceptionSpecs) {
    putStr(out, e.qualifiedName);
    putStr(out, e.signature);
    putU8(out, e.isNoexcept ? 1 : 0);
    putStr(out, e.filePath);
    putU32(out, e.line);
  }
  putU32(out, static_cast<uint32_t>(p.abiLayouts.size()));
  for (const auto &e : p.abiLayouts) {
    putStr(out, e.usr);
    putStr(out, e.qualifiedName);
    putStr(out, e.targetAbi);
    putStr(out, e.filePath);
    putU32(out, e.line);
    putStr(out, e.tuPath);
    putStr(out, e.layout);
  }
  putU32(out, static_cast<uint32_t>(p.noexceptFacts.size()));
  for (const auto &e : p.noexceptFacts) {
    putStr(out, e.usr);
    putStr(out, e.qualifiedName);
    putStr(out, e.filePath);
    putU32(out, e.line);
    putU32(out, e.column);
    putU32(out, e.flags);
    putReasons(out, e.reasons, e.reasonSite, e.reasonFunction);
    putCallees(out, e.callees, e.calleeBits);
  }
  putU32(out, static_cast<uint32_t>(p.exceptionBoundaries.size()));
  for (const auto &e : p.exceptionBoundaries) {
    putU8(out, e.kind);
    putStr(out, e.target);
    putStr(out, e.qualifiedName);
    putStr(out, e.filePath);
    putU32(out, e.line);
    putU32(out, e.column);
    putStr(out, e.api);
    putStr(out, e.apiSite);
    putStr(out, e.receiver);
    putReasons(out, e.reasons, e.reasonSite, e.reasonFunction);
    putCallees(out, e.callees, e.calleeBits);
  }
  putU32(out, static_cast<uint32_t>(p.isaLeak.profiles.size()));
  for (const auto &cp : p.isaLeak.profiles) {
    putStr(out, cp.triple);
    putU32(out, static_cast<uint32_t>(cp.features.size()));
    for (const auto &f : cp.features)
      putStr(out, f);
    putStr(out, cp.fp);
    putU8(out, cp.exceptions ? 1 : 0);
    putU8(out, cp.signedOverflow);
  }
  putU32(out, static_cast<uint32_t>(p.isaLeak.tus.size()));
  for (const auto &tu : p.isaLeak.tus)
    putStr(out, tu);
  putU32(out, static_cast<uint32_t>(p.isaLeak.functions.size()));
  for (const auto &f : p.isaLeak.functions) {
    putStr(out, f.linkageName);
    putStr(out, f.qualifiedName);
    putStr(out, f.filePath);
    putU32(out, f.line);
    putU32(out, f.bodyBits);
    putU32(out, f.ownBits);
  }
  putU32(out, static_cast<uint32_t>(p.isaLeak.sightings.size()));
  for (const auto &st : p.isaLeak.sightings) {
    putU32(out, st.function);
    putU32(out, st.profile);
    putU32(out, st.tu);
  }
  putU32(out, static_cast<uint32_t>(p.checkFacts.size()));
  for (const auto &facts : p.checkFacts) {
    putStr(out, facts.check);
    putStr(out, facts.tu);
    putStr(out, facts.bytes);
  }
  encodeProbe(out, withProbe ? p.probe : TuProbe());
}

bool decodeIndexPayload(Reader &r, CheckIndexPayload &p) {
  uint32_t nOv = r.u32();
  for (uint32_t i = 0; i < nOv && r.ok; ++i) {
    FunctionOverloadEntry e;
    e.qualifiedName = r.str();
    e.headerPath = r.str();
    uint32_t nP = r.u32();
    for (uint32_t j = 0; j < nP && r.ok; ++j)
      e.paramTypes.push_back(r.str());
    e.returnType = r.str();
    e.sourceLine = r.u32();
    p.overloads.push_back(std::move(e));
  }
  uint32_t nGd = r.u32();
  for (uint32_t i = 0; i < nGd && r.ok; ++i) {
    DeductionGuideEntry e;
    e.templateName = r.str();
    e.headerPath = r.str();
    uint32_t nP = r.u32();
    for (uint32_t j = 0; j < nP && r.ok; ++j)
      e.paramTypes.push_back(r.str());
    e.deducedType = r.str();
    e.sourceLine = r.u32();
    p.guides.push_back(std::move(e));
  }
  uint32_t nCov = r.u32();
  for (uint32_t i = 0; i < nCov && r.ok; ++i) {
    CoveragePropertyEntry e;
    e.qualifiedName = r.str();
    e.headerPath = r.str();
    e.sourceLine = r.u32();
    e.enclosingClass = r.str();
    e.gvaLinkage = static_cast<int>(static_cast<int32_t>(r.u32()));
    uint8_t flags = r.u8();
    e.isInlined = flags & 0x01;
    e.isConstexpr = flags & 0x02;
    e.isDefaulted = flags & 0x04;
    e.isTrivial = flags & 0x08;
    e.isVirtual = flags & 0x10;
    e.isStaticMethod = flags & 0x20;
    e.isImplicitlyInstantiable = flags & 0x40;
    e.templatedKind = static_cast<int>(static_cast<int32_t>(r.u32()));
    e.storageClass = static_cast<int>(static_cast<int32_t>(r.u32()));
    e.formalLinkage = static_cast<int>(static_cast<int32_t>(r.u32()));
    e.bodyStmtCount = r.u32();
    e.signature = r.str();
    p.coverage.push_back(std::move(e));
  }
  p.baseEdges = readStringPairs(r);
  p.ctorEdges = readStringPairs(r);
  p.convOpEdges = readStringPairs(r);
  uint32_t nOdr = r.u32();
  for (uint32_t i = 0; i < nOdr && r.ok; ++i) {
    OdrEntry e;
    e.qualifiedName = r.str();
    e.signature = r.str();
    e.isClass = r.u8() != 0;
    e.enclosingClass = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    e.odrHash = r.u64();
    e.tuPath = r.str();
    p.odrEntries.push_back(std::move(e));
  }
  uint32_t nSpec = r.u32();
  for (uint32_t i = 0; i < nSpec && r.ok; ++i) {
    SpecializationEntry e;
    e.templateName = r.str();
    e.argsString = r.str();
    e.headerPath = r.str();
    e.line = r.u32();
    e.resolutionSummary = r.str();
    p.specializations.push_back(std::move(e));
  }
  uint32_t nDef = r.u32();
  for (uint32_t i = 0; i < nDef && r.ok; ++i) {
    DefaultArgEntry e;
    e.qualifiedName = r.str();
    e.signature = r.str();
    e.paramIndex = r.u32();
    e.paramName = r.str();
    e.defaultText = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    p.defaultArgs.push_back(std::move(e));
  }
  uint32_t nInit = r.u32();
  for (uint32_t i = 0; i < nInit && r.ok; ++i) {
    StaticInitEntry e;
    e.qualifiedName = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    uint8_t flags = r.u8();
    e.dynamicInit = flags & 0x01;
    e.isConstructorFn = flags & 0x02;
    uint32_t nRef = r.u32();
    for (uint32_t j = 0; j < nRef && r.ok; ++j)
      e.referencedGlobals.push_back(r.str());
    uint32_t nCall = r.u32();
    for (uint32_t j = 0; j < nCall && r.ok; ++j)
      e.calledFunctions.push_back(r.str());
    e.calledUsrs = readStringPairs(r);
    p.staticInits.push_back(std::move(e));
  }
  uint32_t nSum = r.u32();
  for (uint32_t i = 0; i < nSum && r.ok; ++i) {
    FunctionSummaryEntry e;
    e.qualifiedName = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    uint8_t flags = r.u8();
    e.isNoexcept = flags & 0x01;
    e.hasUncaughtThrow = flags & 0x02;
    auto readList = [&](std::vector<std::string> &list) {
      uint32_t n = r.u32();
      for (uint32_t j = 0; j < n && r.ok; ++j)
        list.push_back(r.str());
    };
    readList(e.calledFunctions);
    readList(e.unguardedCalls);
    e.unguardedCallSites = readStringPairs(r);
    e.uncaughtThrowSite = r.str();
    readList(e.referencedGlobals);
    p.functionSummaries.push_back(std::move(e));
  }
  uint32_t nHs = r.u32();
  for (uint32_t i = 0; i < nHs && r.ok; ++i) {
    HeaderStaticEntry e;
    e.name = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    e.isConst = r.u8() != 0;
    uint32_t nTu = r.u32();
    for (uint32_t j = 0; j < nTu && r.ok; ++j)
      e.tuPaths.push_back(r.str());
    p.headerStatics.push_back(std::move(e));
  }
  uint32_t nXs = r.u32();
  for (uint32_t i = 0; i < nXs && r.ok; ++i) {
    ExceptionSpecEntry e;
    e.qualifiedName = r.str();
    e.signature = r.str();
    e.isNoexcept = r.u8() != 0;
    e.filePath = r.str();
    e.line = r.u32();
    p.exceptionSpecs.push_back(std::move(e));
  }
  uint32_t nAbi = r.u32();
  for (uint32_t i = 0; i < nAbi && r.ok; ++i) {
    AbiLayoutEntry e;
    e.usr = r.str();
    e.qualifiedName = r.str();
    e.targetAbi = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    e.tuPath = r.str();
    e.layout = r.str();
    p.abiLayouts.push_back(std::move(e));
  }
  uint32_t nFacts = r.u32();
  for (uint32_t i = 0; i < nFacts && r.ok; ++i) {
    NoexceptFactEntry e;
    e.usr = r.str();
    e.qualifiedName = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    e.column = r.u32();
    e.flags = r.u32();
    readReasons(r, e.reasons, e.reasonSite, e.reasonFunction);
    readCallees(r, e.callees, e.calleeBits);
    p.noexceptFacts.push_back(std::move(e));
  }
  uint32_t nBoundaries = r.u32();
  for (uint32_t i = 0; i < nBoundaries && r.ok; ++i) {
    ExceptionBoundaryEntry e;
    e.kind = r.u8();
    if (e.kind > ExceptionBoundaryEntry::CCallback)
      r.ok = false;
    e.target = r.str();
    e.qualifiedName = r.str();
    e.filePath = r.str();
    e.line = r.u32();
    e.column = r.u32();
    e.api = r.str();
    e.apiSite = r.str();
    e.receiver = r.str();
    readReasons(r, e.reasons, e.reasonSite, e.reasonFunction);
    readCallees(r, e.callees, e.calleeBits);
    p.exceptionBoundaries.push_back(std::move(e));
  }
  IsaLeakPayload &isa = p.isaLeak;
  uint32_t nProfiles = r.u32();
  for (uint32_t i = 0; i < nProfiles && r.ok; ++i) {
    CodegenProfile cp;
    cp.triple = r.str();
    uint32_t nFeatures = r.u32();
    for (uint32_t k = 0; k < nFeatures && r.ok; ++k) {
      cp.features.push_back(r.str());
      // The analysis intersects feature lists: sorted and unique.
      if (k > 0 && !(cp.features[k - 1] < cp.features[k]))
        r.ok = false;
    }
    cp.fp = r.str();
    cp.exceptions = r.u8() != 0;
    cp.signedOverflow = r.u8();
    isa.profiles.push_back(std::move(cp));
  }
  uint32_t nTus = r.u32();
  for (uint32_t i = 0; i < nTus && r.ok; ++i)
    isa.tus.push_back(r.str());
  uint32_t nFunctions = r.u32();
  for (uint32_t i = 0; i < nFunctions && r.ok; ++i) {
    EmittedFunction f;
    f.linkageName = r.str();
    f.qualifiedName = r.str();
    f.filePath = r.str();
    f.line = r.u32();
    f.bodyBits = r.u32();
    f.ownBits = r.u32();
    isa.functions.push_back(std::move(f));
  }
  uint32_t nSightings = r.u32();
  for (uint32_t i = 0; i < nSightings && r.ok; ++i) {
    IsaLeakSighting st;
    st.function = r.u32();
    st.profile = r.u32();
    st.tu = r.u32();
    if (st.function >= isa.functions.size() ||
        st.profile >= isa.profiles.size() || st.tu >= isa.tus.size())
      r.ok = false;
    isa.sightings.push_back(st);
  }
  uint32_t nCheckFacts = r.u32();
  for (uint32_t i = 0; i < nCheckFacts && r.ok; ++i) {
    CheckFacts facts;
    facts.check = r.str();
    facts.tu = r.str();
    facts.bytes = r.str();
    p.checkFacts.push_back(std::move(facts));
  }
  return decodeProbe(r, p.probe);
}

void putOutcome(std::string &out, const TuOutcome &outcome) {
  putU8(out, static_cast<uint8_t>(outcome.status));
  putStr(out, outcome.detail);
}

bool readOutcome(Reader &r, TuOutcome &outcome) {
  uint8_t status = r.u8();
  outcome.detail = r.str();
  if (status > static_cast<uint8_t>(TuStatus::TimedOut))
    r.ok = false;
  outcome.status = static_cast<TuStatus>(status);
  return r.ok;
}

void encodeDiagnostics(std::string &out,
                       const std::vector<Diagnostic> &diags) {
  putU32(out, static_cast<uint32_t>(diags.size()));
  for (const auto &d : diags) {
    putU32(out, static_cast<uint32_t>(d.kind));
    putStr(out, d.callLocation);
    putStr(out, d.resolvedDecl);
    putStr(out, d.betterDecl);
    putStr(out, d.missingHeader);
    putStr(out, d.message);
    putStr(out, d.checkName);
    putU32(out, static_cast<uint32_t>(d.entities.size()));
    for (const auto &e : d.entities)
      putStr(out, e);
    putStr(out, d.scope);
    putStr(out, d.file);
    putU32(out, d.rank);
  }
}

bool decodeDiagnostics(Reader &r, std::vector<Diagnostic> &out) {
  uint32_t nDiag = r.u32();
  for (uint32_t i = 0; i < nDiag && r.ok; ++i) {
    Diagnostic d;
    // A kind outside the enum is damage (or a future build's check), and
    // loading it into the enum is undefined: the record is refused.
    const uint32_t kind = r.u32();
    if (kind > static_cast<uint32_t>(Diagnostic::Custom)) {
      r.ok = false;
      break;
    }
    d.kind = static_cast<Diagnostic::Kind>(kind);
    d.callLocation = r.str();
    d.resolvedDecl = r.str();
    d.betterDecl = r.str();
    d.missingHeader = r.str();
    d.message = r.str();
    d.checkName = r.str();
    uint32_t nEntities = r.u32();
    for (uint32_t k = 0; k < nEntities && r.ok; ++k)
      d.entities.push_back(r.str());
    d.scope = r.str();
    d.file = r.str();
    d.rank = r.u32();
    out.push_back(std::move(d));
  }
  return r.ok;
}

} // namespace

// ---------------------------------------------------------------------------
// Open / load
// ---------------------------------------------------------------------------

std::unique_ptr<CheckCheckpoint>
CheckCheckpoint::open(const std::string &path, uint64_t optionsFingerprint) {
  std::unique_ptr<CheckCheckpoint> ckpt(new CheckCheckpoint());
  ckpt->path_ = path;

  // One run per journal: a second run would truncate records the first
  // is still appending (see below). Held for the checkpoint's lifetime.
  // A lock file that cannot be created (read-only directory) is no
  // reason to refuse: the journal itself would fail to open then.
  std::string lockError;
  bool busy = false;
  ckpt->lock_ =
      IndexWriteLock::acquire(path, /*wait=*/false, &lockError, &busy);
  if (!ckpt->lock_ && busy) {
    llvm::errs() << "check: checkpoint " << path
                 << " is in use by another run (" << lockError << ")\n";
    return nullptr;
  }

  // Where appends continue: the end of the last record that loaded
  // cleanly. Anything after it (a record cut short by a kill, a damaged
  // one, garbage) is truncated away before appending, or new records
  // would land behind it where no later load could reach them.
  bool reuse = false;
  uint64_t validEnd = 0, fileSize = 0;
  if (auto bufOrErr = llvm::MemoryBuffer::getFile(path)) {
    const auto &buf = *bufOrErr.get();
    fileSize = buf.getBufferSize();
    if (buf.getBufferSize() >= kHeaderSize &&
        std::memcmp(buf.getBufferStart(), kMagic, 4) == 0) {
      Reader header{buf.getBufferStart() + 4, kHeaderSize - 4};
      uint32_t version = header.u32();
      uint64_t fingerprint = header.u64();
      if (version == kVersion && fingerprint == optionsFingerprint) {
        validEnd = kHeaderSize +
                   ckpt->loadRecords(buf.getBufferStart() + kHeaderSize,
                                     buf.getBufferSize() - kHeaderSize);
        reuse = true;
      } else {
        llvm::errs() << "check: checkpoint " << path
                     << " was written with a different format/options — "
                        "starting fresh\n";
      }
    }
  }

  if (!reuse) {
    // A fresh journal is published whole (header only), so a kill here
    // never leaves a headerless file behind.
    std::string header;
    header.append(kMagic, 4);
    putU32(header, kVersion);
    putU64(header, optionsFingerprint);
    std::string error;
    if (!writeFileAtomically(
            path, [&](llvm::raw_ostream &os) { os << header; }, &error)) {
      llvm::errs() << "check: checkpoint: " << error << "\n";
      return nullptr;
    }
    validEnd = fileSize = kHeaderSize;
  }

  int fd = -1;
  if (std::error_code ec = llvm::sys::fs::openFileForWrite(
          path, fd, llvm::sys::fs::CD_OpenExisting,
          llvm::sys::fs::OF_Append)) {
    llvm::errs() << "check: checkpoint: cannot open " << path << ": "
                 << ec.message() << "\n";
    return nullptr;
  }
  if (validEnd < fileSize) {
    if (std::error_code ec = llvm::sys::fs::resize_file(fd, validEnd)) {
      llvm::errs() << "check: checkpoint: cannot truncate the damaged "
                      "tail of "
                   << path << ": " << ec.message() << "\n";
      llvm::sys::Process::SafelyCloseFileDescriptor(fd);
      return nullptr;
    }
    llvm::errs() << "check: checkpoint " << path << ": dropped "
                 << (fileSize - validEnd)
                 << " byte(s) of truncated or damaged records at the end\n";
  }
  ckpt->out_ = std::make_unique<llvm::raw_fd_ostream>(fd,
                                                      /*shouldClose=*/true);
  return ckpt;
}

CheckCheckpoint::~CheckCheckpoint() = default;

size_t CheckCheckpoint::loadRecords(const char *data, size_t size) {
  Reader stream{data, size};
  size_t validEnd = 0;
  while (stream.ok && stream.pos < stream.size) {
    uint8_t kind = stream.u8();
    uint32_t len = stream.u32();
    // Widened: `len + 4` in uint32_t wraps for len >= 0xFFFFFFFC.
    if (!stream.need(static_cast<size_t>(len) + 4))
      break; // truncated tail (killed mid-append) — keep what we have
    const char *payload = stream.data + stream.pos;
    stream.pos += len;
    uint32_t checksum = stream.u32();
    if (checksum != fnv32(payload, len))
      break; // corrupt tail
    validEnd = stream.pos;

    Reader r{payload, len};
    switch (kind) {
    case kKindAttempt: {
      uint8_t phase = r.u8();
      std::string tu = r.str();
      FileStamp stamp;
      stamp.path = tu;
      stamp.mtimeNs = r.u64();
      stamp.size = r.u64();
      if (!r.ok)
        break;
      // Optional trailer: the outcome that used this attempt up.
      std::optional<TuOutcome> why;
      if (r.pos < r.size) {
        TuOutcome outcome;
        if (!readOutcome(r, outcome))
          break;
        why = std::move(outcome);
      }
      countAttempt(attempts_[attemptKey(phase, tu)], stamp, why);
      break;
    }
    case kKindPhase1: {
      Phase1Record rec;
      std::string tu = r.str();
      rec.stamp.path = tu;
      rec.stamp.mtimeNs = r.u64();
      rec.stamp.size = r.u64();
      if (!readOutcome(r, rec.outcome) || !decodeIndexPayload(r, rec.payload))
        break;
      // Completion clears the attempt counter for this TU/phase.
      attempts_.erase(attemptKey(kPhaseIndex, tu));
      phase1_[tu] = std::move(rec);
      break;
    }
    case kKindPhase2: {
      Phase2Record rec;
      std::string tu = r.str();
      rec.stamp.path = tu;
      rec.stamp.mtimeNs = r.u64();
      rec.stamp.size = r.u64();
      rec.indexSetHash = r.u64();
      if (!readOutcome(r, rec.outcome) ||
          !decodeDiagnostics(r, rec.diagnostics))
        break;
      attempts_.erase(attemptKey(kPhaseAnalyze, tu));
      phase2_[tu] = std::move(rec);
      break;
    }
    default:
      // Unknown record kind from a future minor revision: skip it (length
      // framing makes that safe).
      break;
    }
  }
  return validEnd;
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

unsigned CheckCheckpoint::attempts(uint8_t phase, const std::string &tu,
                                    const FileStamp &stamp,
                                    std::optional<TuOutcome> *why) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = attempts_.find(attemptKey(phase, tu));
  if (it == attempts_.end() || !(it->second.stamp == stamp))
    return 0;
  if (why)
    *why = it->second.why;
  return it->second.count;
}

const TuOutcome CheckCheckpoint::kCleanParse{TuStatus::Indexed, ""};

bool CheckCheckpoint::replayPhase1(const std::string &tu,
                                    const FileStamp &stamp, GlobalIndex &into,
                                    TuOutcome *outcome) const {
  const Phase1Record *rec = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = phase1_.find(tu);
    // Only a clean parse is a trustworthy record (TuOutcome.h): a TU that
    // failed is re-parsed, so fixing its cause (a missing generated
    // header) clears the failure.
    if (it == phase1_.end() || !(it->second.stamp == stamp) ||
        it->second.outcome.status != TuStatus::Indexed)
      return false;
    rec = &it->second;
  }
  // Replay outside the lock: the loaded maps are append-only per run and
  // this record can't be evicted.
  rec->payload.applyTo(into);
  if (outcome)
    *outcome = rec->outcome;
  return true;
}

bool CheckCheckpoint::replayPhase2(const std::string &tu,
                                    const FileStamp &stamp,
                                    uint64_t indexSetHash,
                                    std::vector<Diagnostic> &out,
                                    TuOutcome *outcome) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = phase2_.find(tu);
  if (it == phase2_.end() || !(it->second.stamp == stamp) ||
      it->second.indexSetHash != indexSetHash ||
      it->second.outcome.status != TuStatus::Indexed)
    return false;
  if (outcome)
    *outcome = it->second.outcome;
  out.insert(out.end(), it->second.diagnostics.begin(),
             it->second.diagnostics.end());
  return true;
}

// ---------------------------------------------------------------------------
// Appends
// ---------------------------------------------------------------------------

void CheckCheckpoint::appendRecord(uint8_t kind, const std::string &payload) {
  std::string framed;
  framed.reserve(payload.size() + 9);
  putU8(framed, kind);
  putU32(framed, static_cast<uint32_t>(payload.size()));
  framed.append(payload);
  putU32(framed, fnv32(payload.data(), payload.size()));

  std::lock_guard<std::mutex> lock(mutex_);
  if (!out_)
    return;
  *out_ << framed;
  out_->flush(); // one syscall per record: survives SIGKILL from here on
  if (out_->has_error()) {
    // A full disk or I/O error: the record may be partly written, so
    // stop journaling (the next resume truncates the torn record) rather
    // than append behind it. The run itself goes on.
    llvm::errs() << "check: checkpoint: cannot append to " << path_ << ": "
                 << out_->error().message()
                 << " — continuing without the checkpoint\n";
    out_->clear_error();
    out_.reset();
  }
}

void CheckCheckpoint::recordAttempt(uint8_t phase, const std::string &tu,
                                     const FileStamp &stamp,
                                     const std::optional<TuOutcome> &why) {
  std::string payload;
  putU8(payload, phase);
  putStr(payload, tu);
  putStamp(payload, stamp);
  if (why)
    putOutcome(payload, *why);
  appendRecord(kKindAttempt, payload);

  // Mirror the load-time counting so same-process queries agree with what
  // a reload would see.
  std::lock_guard<std::mutex> lock(mutex_);
  countAttempt(attempts_[attemptKey(phase, tu)], stamp, why);
}

void CheckCheckpoint::recordPhase1(const std::string &tu,
                                    const FileStamp &stamp,
                                    const GlobalIndex &shard,
                                    const TuOutcome &outcome) {
  recordPhase1(tu, stamp, CheckIndexPayload::capture(shard), outcome);
}

void CheckCheckpoint::recordPhase1(const std::string &tu,
                                    const FileStamp &stamp,
                                    const CheckIndexPayload &contribution,
                                    const TuOutcome &outcome) {
  std::string payload;
  putStr(payload, tu);
  putStamp(payload, stamp);
  putOutcome(payload, outcome);
  // Without the probe: a replayed TU is always analyzed (Checkpoint.h).
  encodeIndexPayload(payload, contribution, /*withProbe=*/false);
  appendRecord(kKindPhase1, payload);

  // Mirror the load-time semantics for this process's own appends, so a
  // just-completed TU doesn't read as poisoned within the same run.
  std::lock_guard<std::mutex> lock(mutex_);
  attempts_.erase(attemptKey(kPhaseIndex, tu));
}

void CheckCheckpoint::recordPhase2(const std::string &tu,
                                    const FileStamp &stamp,
                                    uint64_t indexSetHash,
                                    const std::vector<Diagnostic> &diags,
                                    const TuOutcome &outcome) {
  std::string payload;
  putStr(payload, tu);
  putStamp(payload, stamp);
  putU64(payload, indexSetHash);
  putOutcome(payload, outcome);
  encodeDiagnostics(payload, diags);
  appendRecord(kKindPhase2, payload);

  std::lock_guard<std::mutex> lock(mutex_);
  attempts_.erase(attemptKey(kPhaseAnalyze, tu));
}

// ---------------------------------------------------------------------------
// Worker shard files
// ---------------------------------------------------------------------------

namespace {

// Shard/handoff file framing: magic, u32 version, u32 entry count, then per
// entry: str tu, u32 payloadLen, payload, u32 fnv32(payload). All-or-nothing
// on read (workers write complete files then exit 0).
// v2: index payloads gained odrEntries. v3: specializations.
// v4: defaultArgs. v5: staticInits. v6: functionSummaries.
// v7: headerStatics. v8: exceptionSpecs. v9: index and diagnostics
// entries lead with the TU's parse outcome; diagnostics carry entities.
// v10: diagnostics carry their enclosing scope.
// v11: odrEntries carry tuPath, specializations carry resolutionSummary,
// functionSummaries carry unguardedCallSites & uncaughtThrowSite,
// diagnostics carry file. v12: computed ABI record layouts. v13: the
// could-be-internal Diagnostic kinds renumber Custom. v14: noexcept facts;
// diagnostics carry rank; three more Diagnostic kinds precede Custom.
// v15: isa-leak codegen profiles and emitted functions; IsaLeak_Divergent
// and IsaLeak_Inlined precede Custom. v16: noexcept facts carry reasons
// and keep a refuted function's Exit callees; exception-boundary entries.
// v17: the unsynchronized-shared-global Diagnostic kinds renumber Custom.
// v18: the lock-order-inversion Diagnostic kinds renumber Custom.
// v19: staticInits carry calledUsrs. v20: an index payload ends with the
// TU's phase-2 probe. v21: the fact checks' facts (check/FactCheck.h)
// precede it.
constexpr uint32_t kShardVersion = 21;

bool writeShardFile(const std::string &path, const char magic[4],
                    const std::vector<std::pair<std::string, std::string>>
                        &tuPayloads) {
  std::string buf;
  buf.append(magic, 4);
  putU32(buf, kShardVersion);
  putU32(buf, static_cast<uint32_t>(tuPayloads.size()));
  for (const auto &[tu, payload] : tuPayloads) {
    putStr(buf, tu);
    putU32(buf, static_cast<uint32_t>(payload.size()));
    buf.append(payload);
    putU32(buf, fnv32(payload.data(), payload.size()));
  }
  // Shards and the handoff file live in a temp directory and are read
  // back at once: atomic, but not worth two fsyncs per batch.
  std::string error;
  if (!writeFileAtomically(
          path, [&](llvm::raw_ostream &os) { os << buf; }, &error,
          /*durable=*/false)) {
    llvm::errs() << "check: " << error << "\n";
    return false;
  }
  return true;
}

bool readShardFile(
    const std::string &path, const char magic[4],
    const std::function<bool(const std::string &tu, Reader &r)> &fn) {
  auto bufOrErr = llvm::MemoryBuffer::getFile(path);
  if (!bufOrErr)
    return false;
  const auto &buf = *bufOrErr.get();
  Reader stream{buf.getBufferStart(), buf.getBufferSize()};
  if (!stream.need(8) || std::memcmp(buf.getBufferStart(), magic, 4) != 0)
    return false;
  stream.pos = 4;
  if (stream.u32() != kShardVersion)
    return false;
  uint32_t count = stream.u32();
  for (uint32_t i = 0; i < count; ++i) {
    std::string tu = stream.str();
    uint32_t len = stream.u32();
    // Widened: `len + 4` in uint32_t wraps for len >= 0xFFFFFFFC.
    if (!stream.need(static_cast<size_t>(len) + 4))
      return false;
    const char *payload = stream.data + stream.pos;
    stream.pos += len;
    if (stream.u32() != fnv32(payload, len))
      return false;
    Reader r{payload, len};
    if (!fn(tu, r))
      return false;
  }
  return stream.ok;
}

constexpr char kIndexShardMagic[4] = {'V', 'Y', 'A', 'I'};
constexpr char kDiagShardMagic[4] = {'V', 'Y', 'A', 'D'};
constexpr char kGlobalIndexMagic[4] = {'V', 'Y', 'G', 'I'};

} // namespace

static TuOutcome outcomeAt(const std::vector<TuOutcome> &outcomes,
                           size_t i) {
  return i < outcomes.size()
             ? outcomes[i]
             : TuOutcome{TuStatus::Skipped, "no outcome reported"};
}

bool writeCheckIndexShard(
    const std::string &path,
    const std::vector<std::pair<std::string, CheckIndexPayload>> &tus,
    const std::vector<TuOutcome> &outcomes) {
  std::vector<std::pair<std::string, std::string>> encoded;
  encoded.reserve(tus.size());
  for (size_t i = 0; i < tus.size(); ++i) {
    const auto &[tu, payload] = tus[i];
    std::string bytes;
    putOutcome(bytes, outcomeAt(outcomes, i));
    encodeIndexPayload(bytes, payload);
    encoded.emplace_back(tu, std::move(bytes));
  }
  return writeShardFile(path, kIndexShardMagic, encoded);
}

bool readCheckIndexShard(
    const std::string &path,
    const std::function<void(const std::string &tu,
                             const CheckIndexPayload &payload)> &fn,
    const CheckOutcomeFn &onOutcome) {
  return readShardFile(path, kIndexShardMagic,
                       [&](const std::string &tu, Reader &r) {
                         TuOutcome outcome;
                         CheckIndexPayload payload;
                         if (!readOutcome(r, outcome) ||
                             !decodeIndexPayload(r, payload))
                           return false;
                         if (onOutcome)
                           onOutcome(tu, outcome);
                         fn(tu, payload);
                         return true;
                       });
}

bool writeCheckDiagShard(
    const std::string &path,
    const std::vector<std::pair<std::string, std::vector<Diagnostic>>> &tus,
    const std::vector<TuOutcome> &outcomes) {
  std::vector<std::pair<std::string, std::string>> encoded;
  encoded.reserve(tus.size());
  for (size_t i = 0; i < tus.size(); ++i) {
    const auto &[tu, diags] = tus[i];
    std::string bytes;
    putOutcome(bytes, outcomeAt(outcomes, i));
    encodeDiagnostics(bytes, diags);
    encoded.emplace_back(tu, std::move(bytes));
  }
  return writeShardFile(path, kDiagShardMagic, encoded);
}

bool readCheckDiagShard(
    const std::string &path,
    const std::function<void(const std::string &tu,
                             std::vector<Diagnostic> diags)> &fn,
    const CheckOutcomeFn &onOutcome) {
  return readShardFile(path, kDiagShardMagic,
                       [&](const std::string &tu, Reader &r) {
                         TuOutcome outcome;
                         std::vector<Diagnostic> diags;
                         if (!readOutcome(r, outcome) ||
                             !decodeDiagnostics(r, diags))
                           return false;
                         if (onOutcome)
                           onOutcome(tu, outcome);
                         fn(tu, std::move(diags));
                         return true;
                       });
}

bool writeGlobalIndexFile(const std::string &path, const GlobalIndex &index) {
  return writeShardFile(
      path, kGlobalIndexMagic,
      {{std::string("<merged>"), [&] {
          std::string bytes;
          auto payload = CheckIndexPayload::capture(index);
          // The handoff feeds phase-2 workers, and the noexcept facts are
          // read only by the parent's index-only pass: on a large project
          // they would be the bulk of a file every worker decodes.
          payload.noexceptFacts.clear();
          payload.exceptionBoundaries.clear();
          payload.isaLeak = IsaLeakPayload();
          payload.checkFacts.clear();
          encodeIndexPayload(bytes, payload);
          return bytes;
        }()}});
}

bool readGlobalIndexFile(const std::string &path, GlobalIndex &into) {
  return readShardFile(path, kGlobalIndexMagic,
                       [&](const std::string &, Reader &r) {
                         CheckIndexPayload payload;
                         if (!decodeIndexPayload(r, payload))
                           return false;
                         payload.applyTo(into);
                         return true;
                       });
}

} // namespace vycor

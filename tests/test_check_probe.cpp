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

// The phase-2 probe (check/TuProbe.h): a TU is parsed a second time only
// when its phase-1 probe shows the analyzer could report on it. Every test
// here compares that against parsing every TU twice.

#include "vycor/check/Analyzer.h"
#include "vycor/check/Checkpoint.h"
#include "vycor/check/GlobalIndex.h"
#include "vycor/check/Indexer.h"
#include "vycor/check/TuProbe.h"
#include "vycor/compat/ToolAdjusters.h"
#include "vycor/ext/Extensions.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"

#include <catch2/catch_test_macros.hpp>
#include <clang/Tooling/CompilationDatabase.h>
#include <clang/Tooling/JSONCompilationDatabase.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace vycor;

namespace {

// A project in which some TUs have each kind of phase-2 finding and most
// have none, for reasons the probe has to tell apart.
struct ProbeFixture {
  std::string absDir;
  std::vector<std::string> names;

  ProbeFixture() {
    llvm::SmallString<128> made;
    REQUIRE(!llvm::sys::fs::createUniqueDirectory("check_probe_fixture", made));
    llvm::SmallString<256> abs;
    REQUIRE(!llvm::sys::fs::real_path(made, abs));
    absDir = std::string(abs.str());

    write("core.hpp", R"cpp(
#pragma once
namespace Lib {
struct V {};
void scale(V, int);
void blend(V, int, double);
void tie(V, long);
void zero();
template <class T> struct Box {
  T v;
  Box(T x) : v(x) {}
};
template <class T> struct Traits {
  static int id() { return 0; }
};
} // namespace Lib
)cpp");
    write("ext_adl.hpp", R"cpp(
#pragma once
#include "core.hpp"
namespace Lib {
void scale(V, double);
void zero(int);
} // namespace Lib
)cpp");
    write("ext_amb.hpp", R"cpp(
#pragma once
#include "core.hpp"
namespace Lib {
void blend(V, double, int);
} // namespace Lib
)cpp");
    write("ext_tie.hpp", R"cpp(
#pragma once
#include "core.hpp"
namespace Lib {
void tie(V, short);
} // namespace Lib
)cpp");
    write("guide.hpp", R"cpp(
#pragma once
#include "core.hpp"
namespace Lib {
struct Str {
  Str(const char *) {}
};
Box(const char *) -> Box<Str>;
} // namespace Lib
)cpp");
    write("spec.hpp", R"cpp(
#pragma once
#include "core.hpp"
namespace Lib {
template <> struct Traits<int> {
  static int id() { return 1; }
};
} // namespace Lib
)cpp");
    write("uses.hpp", R"cpp(
#pragma once
#include "core.hpp"
inline void headerUse() {
  Lib::V v;
  scale(v, 1.5); // a call outside any main file
}
)cpp");

    // One TU per finding kind: each sees core.hpp alone.
    tu("adl_bad.cpp", R"cpp(
#include "core.hpp"
void adlBad() {
  Lib::V v;
  scale(v, 1.5);
}
)cpp");
    tu("amb_bad.cpp", R"cpp(
#include "core.hpp"
void ambBad() {
  Lib::V v;
  blend(v, 1, 2);
}
)cpp");
    tu("tie_bad.cpp", R"cpp(
#include "core.hpp"
void tieBad() {
  Lib::V v;
  tie(v, 1);
}
)cpp");
    tu("ctad_bad.cpp", R"cpp(
#include "core.hpp"
void ctadBad() { Lib::Box b("text"); }
)cpp");
    tu("spec_bad.cpp", R"cpp(
#include "core.hpp"
int specBad() { return Lib::Traits<int>::id() + Lib::Traits<long>::id(); }
)cpp");
    tu("two_bad.cpp", R"cpp(
#include "core.hpp"
int twoBad() {
  Lib::V v;
  scale(v, 2.5);
  scale(v, 3.5);
  return Lib::Traits<int>::id();
}
)cpp");
    // The same code with every header visible: nothing to report, though
    // the probe records the same calls and instantiations.
    tu("good_all.cpp", R"cpp(
#include "ext_adl.hpp"
#include "ext_amb.hpp"
#include "ext_tie.hpp"
#include "guide.hpp"
#include "spec.hpp"
int goodAll() {
  Lib::V v;
  scale(v, 1.5);
  blend(v, 1, 2);
  tie(v, 1);
  Lib::Box b("text");
  return Lib::Traits<int>::id();
}
)cpp");
    // Calls the invisible overloads do not win.
    for (int i = 0; i < 4; ++i)
      tu("clean_" + std::to_string(i) + ".cpp", R"cpp(
#include "core.hpp"
int cleanUse)cpp" + std::to_string(i) + R"cpp(() {
  Lib::V v;
  scale(v, 1);        // the resolved overload is exact
  Lib::scale(v, 1.5); // qualified: not an ADL call
  using Lib::zero;
  zero();             // no arguments: never scored
  return Lib::Traits<long>::id();
}
)cpp");
    tu("header_call.cpp", R"cpp(
#include "uses.hpp"
void headerCall() { headerUse(); }
)cpp");
    tu("anonymous.cpp", R"cpp(
namespace {
struct A {};
void local(A, int) {}
void local(A, double) {}
} // namespace
void anonymous() {
  A a;
  local(a, 1);
}
)cpp");
    // A parse error after a finding: analyzed on a partial AST either way.
    tu("broken.cpp", R"cpp(
#include "core.hpp"
void broken() {
  Lib::V v;
  scale(v, 4.5);
  undeclaredFunction();
}
)cpp");
    for (int i = 0; i < 3; ++i)
      tu("unrelated_" + std::to_string(i) + ".cpp",
         "int unrelated" + std::to_string(i) + "() { return " +
             std::to_string(i) + "; }\n");
  }

  ~ProbeFixture() {
    std::error_code ec;
    for (llvm::sys::fs::directory_iterator it(absDir, ec), end;
         !ec && it != end; it.increment(ec))
      llvm::sys::fs::remove(it->path());
    llvm::sys::fs::remove(absDir);
  }

  void write(const std::string &name, const std::string &content) const {
    std::ofstream out(absDir + "/" + name, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out << content;
  }
  void tu(const std::string &name, const std::string &content) {
    write(name, content);
    names.push_back(name);
  }

  std::vector<std::string> files() const {
    std::vector<std::string> out;
    for (const std::string &name : names)
      out.push_back(absDir + "/" + name);
    return out;
  }

  clang::tooling::FixedCompilationDatabase db() const {
    // The fixture converts double literals to int on purpose.
    return clang::tooling::FixedCompilationDatabase(
        ".", {"-std=c++17", "-Wno-literal-conversion"});
  }
};

bool isPhase2Kind(Diagnostic::Kind kind) {
  return kind == Diagnostic::ADL_Fallback ||
         kind == Diagnostic::ADL_Ambiguity ||
         kind == Diagnostic::ADL_SameScore ||
         kind == Diagnostic::CTAD_Fallback ||
         kind == Diagnostic::Specialization_Invisible;
}

// Every field of a diagnostic, so "equal" means what a report would print.
using DiagnosticKey =
    std::tuple<int, std::string, std::string, std::string, std::string,
               std::string, std::string, std::string,
               std::vector<std::string>, std::string, unsigned, bool>;
std::vector<DiagnosticKey> keysOf(const std::vector<Diagnostic> &diags) {
  std::vector<DiagnosticKey> out;
  for (const Diagnostic &d : diags)
    out.emplace_back(static_cast<int>(d.kind), d.file, d.callLocation,
                     d.resolvedDecl, d.betterDecl, d.missingHeader, d.message,
                     d.checkName, d.entities, d.scope, d.rank, d.note);
  return out; // in report order: the order is part of what is compared
}

std::set<std::string> filesWithPhase2Findings(
    const std::vector<Diagnostic> &diags) {
  std::set<std::string> out;
  for (const Diagnostic &d : diags)
    if (isPhase2Kind(d.kind))
      out.insert(d.file);
  return out;
}

struct Run {
  std::vector<Diagnostic> diags;
  AnalysisReport report;
};
Run runWith(const clang::tooling::CompilationDatabase &compDb,
            const std::vector<std::string> &files, AnalysisOptions opts,
            bool elide) {
  opts.elideSecondParse = elide;
  Run run;
  run.diags = runAnalysis(compDb, files, opts, nullptr, &run.report);
  return run;
}

struct CheckpointFile {
  std::string path;
  explicit CheckpointFile(std::string p) : path(std::move(p)) { remove(); }
  ~CheckpointFile() { remove(); }
  void remove() const {
    std::remove(path.c_str());
    std::remove((path + ".lock").c_str());
  }
};

struct RegistryReset {
  RegistryReset() { ExtensionRegistry::instance().clear(); }
  ~RegistryReset() { ExtensionRegistry::instance().clear(); }
};

class CountingCheck : public Check {
public:
  std::string name() const override { return "probe-test-count"; }
  void checkTU(clang::ASTContext &, const GlobalIndex &,
               std::vector<Diagnostic> &out) override {
    Diagnostic diag;
    diag.kind = Diagnostic::Custom;
    diag.message = "seen";
    out.push_back(std::move(diag));
  }
};

} // namespace

TEST_CASE("Only the TUs the analyzer reports on are parsed a second time, "
          "with the same report",
          "[CheckProbe]") {
  ProbeFixture fx;
  auto compDb = fx.db();
  const auto files = fx.files();

  struct Variant {
    const char *name;
    AnalysisOptions opts;
  };
  std::vector<Variant> variants;
  variants.push_back({"default", {}});
  {
    AnalysisOptions o;
    o.warnSameScore = true;
    variants.push_back({"same-score", o});
  }
  {
    AnalysisOptions o;
    o.modelConvertibility = true;
    o.warnSameScore = true;
    variants.push_back({"convertibility", o});
  }
  {
    AnalysisOptions o;
    o.enableAdlDiag = false;
    variants.push_back({"no-adl", o});
  }
  {
    AnalysisOptions o;
    o.enableCtadDiag = false;
    variants.push_back({"no-ctad", o});
  }
  {
    AnalysisOptions o;
    o.enableSpecializationDiag = false;
    variants.push_back({"no-specialization", o});
  }
  {
    AnalysisOptions o;
    o.enableAdlDiag = o.enableCtadDiag = o.enableSpecializationDiag = false;
    variants.push_back({"none", o});
  }
  {
    AnalysisOptions o;
    o.threadCount = 4;
    o.warnSameScore = true;
    variants.push_back({"threads", o});
  }

  for (const Variant &variant : variants) {
    INFO("variant " << variant.name);
    const Run every = runWith(compDb, files, variant.opts, /*elide=*/false);
    const Run elided = runWith(compDb, files, variant.opts, /*elide=*/true);

    CHECK(every.report.secondParses == files.size());
    CHECK(keysOf(elided.diags) == keysOf(every.diags));
    CHECK(elided.report.tus == every.report.tus);
    // On this fixture the probe is exact: a second parse for each TU with
    // a phase-2 finding and for no other.
    CHECK(elided.report.secondParses ==
          filesWithPhase2Findings(every.diags).size());
  }

  // The fixture does produce every kind (with the same-score warning on),
  // so the comparisons above are not between empty reports.
  AnalysisOptions all;
  all.warnSameScore = true;
  const Run run = runWith(compDb, files, all, /*elide=*/true);
  std::set<Diagnostic::Kind> kinds;
  for (const Diagnostic &d : run.diags)
    kinds.insert(d.kind);
  for (Diagnostic::Kind kind :
       {Diagnostic::ADL_Fallback, Diagnostic::ADL_Ambiguity,
        Diagnostic::ADL_SameScore, Diagnostic::CTAD_Fallback,
        Diagnostic::Specialization_Invisible})
    CHECK(kinds.count(kind) == 1);
  // adl_bad, amb_bad, tie_bad, ctad_bad, spec_bad, two_bad, broken.
  CHECK(run.report.secondParses == 7);
}

TEST_CASE("A file compiled by several commands is judged on every one of them",
          "[CheckProbe]") {
  // multi.cpp has a finding under one of its two commands only: without
  // WITH_EXT the better overload's header is not included. Whichever parse
  // comes last, the other one's call must not be lost.
  ProbeFixture fx;
  fx.write("multi.cpp", R"cpp(
#include "core.hpp"
#ifdef WITH_EXT
#include "ext_adl.hpp"
#endif
void multi() {
  Lib::V v;
  scale(v, 1.5);
}
)cpp");
  const std::string multi = fx.absDir + "/multi.cpp";
  const auto command = [&](const std::string &extra) {
    return "{\"directory\": \"" + fx.absDir + "\", \"file\": \"" + multi +
           "\", \"arguments\": [\"clang++\", \"-std=c++17\", "
           "\"-Wno-literal-conversion\", " +
           extra + "\"-c\", \"" + multi + "\"]}";
  };
  const std::string with = command("\"-DWITH_EXT\", ");
  const std::string without = command("");
  for (const std::string &json :
       {"[" + without + "," + with + "]", "[" + with + "," + without + "]"}) {
    std::string error;
    auto compDb = clang::tooling::JSONCompilationDatabase::loadFromBuffer(
        json, error, clang::tooling::JSONCommandLineSyntax::AutoDetect);
    REQUIRE(compDb);
    const Run every = runWith(*compDb, {multi}, AnalysisOptions(), false);
    const Run elided = runWith(*compDb, {multi}, AnalysisOptions(), true);
    REQUIRE(filesWithPhase2Findings(every.diags).size() == 1);
    CHECK(keysOf(elided.diags) == keysOf(every.diags));
    CHECK(elided.report.secondParses == 1);
    // With index-only checks alone, no parse could add a finding.
    AnalysisOptions indexOnly;
    indexOnly.enableAdlDiag = false;
    indexOnly.enableCtadDiag = false;
    indexOnly.enableSpecializationDiag = false;
    CHECK(runWith(*compDb, {multi}, indexOnly, true).report.secondParses == 0);
  }
}

TEST_CASE("A check that reads every AST keeps the second parse of every TU",
          "[CheckProbe]") {
  ProbeFixture fx;
  auto compDb = fx.db();
  const auto files = fx.files();

  SECTION("callback-under-lock") {
    AnalysisOptions opts;
    opts.enableCallbackUnderLockDiag = true;
    const Run run = runWith(compDb, files, opts, /*elide=*/true);
    CHECK(run.report.secondParses == files.size());
  }
  SECTION("an organization's per-TU check") {
    RegistryReset reset;
    ExtensionRegistry::instance().addCheck(
        [] { return std::make_unique<CountingCheck>(); });
    AnalysisOptions opts;
    const Run run = runWith(compDb, files, opts, /*elide=*/true);
    CHECK(run.report.secondParses == files.size());
    size_t seen = 0;
    for (const Diagnostic &d : run.diags)
      seen += d.kind == Diagnostic::Custom;
    CHECK(seen == files.size());

    // Disabled, it no longer needs the ASTs.
    opts.disabledChecks = {"probe-test-count"};
    const Run without = runWith(compDb, files, opts, /*elide=*/true);
    CHECK(without.report.secondParses < files.size());
  }
}

TEST_CASE("A resumed run replays the cleared TUs' results but never a probe",
          "[CheckProbe][checkpoint]") {
  ProbeFixture fx;
  auto compDb = fx.db();
  const auto files = fx.files();
  CheckpointFile journal(fx.absDir + "/../check_probe_journal.vycj");

  AnalysisOptions plain;
  const Run expected = runWith(compDb, files, plain, /*elide=*/false);
  const size_t withFindings = filesWithPhase2Findings(expected.diags).size();
  REQUIRE(withFindings > 0);

  AnalysisOptions journaled;
  journaled.checkpointPath = journal.path;
  const Run first = runWith(compDb, files, journaled, /*elide=*/true);
  CHECK(keysOf(first.diags) == keysOf(expected.diags));
  CHECK(first.report.secondParses == withFindings);

  // Everything replays, the cleared TUs' empty results included. The one
  // exception is the TU that did not parse cleanly: its records never
  // replay, and it has a finding, so it is parsed twice again.
  const Run second = runWith(compDb, files, journaled, /*elide=*/true);
  CHECK(keysOf(second.diags) == keysOf(expected.diags));
  CHECK(second.report.tus == expected.report.tus);
  CHECK(second.report.secondParses == 1);

  // One TU changes: every phase-2 record is void. A TU whose phase 1
  // replays has no probe and is analyzed. The TUs indexed again have a
  // fresh one: the edited TU and good_all.cpp (a parse error, so its
  // record never replays) are cleared, broken.cpp has a finding.
  fx.write("unrelated_0.cpp", "int unrelated0() { return 100; }\n");
  const Run afterEdit = runWith(compDb, files, journaled, /*elide=*/true);
  const Run afterEditExpected = runWith(compDb, files, plain, /*elide=*/false);
  CHECK(keysOf(afterEdit.diags) == keysOf(afterEditExpected.diags));
  CHECK(afterEdit.report.secondParses == files.size() - 2);
}

TEST_CASE("A header edited under a journal is seen by the resumed run",
          "[CheckProbe][checkpoint]") {
  // The journal stamps a TU's own file only. via_mid.cpp is unchanged, but
  // the header it includes stops including the better overload's header:
  // the finding exists only in a fresh parse of via_mid.cpp, which a
  // journaled probe of its first parse would have skipped. A resumed run
  // that elides reports what a resumed run that parses every TU reports
  // (both replay the same phase-1 records).
  ProbeFixture fx;
  fx.write("mid.hpp", "#pragma once\n#include \"ext_adl.hpp\"\n");
  fx.tu("via_mid.cpp", R"cpp(
#include "mid.hpp"
void viaMid() {
  Lib::V v;
  scale(v, 1.5);
}
)cpp");
  auto compDb = fx.db();
  const auto files = fx.files();
  const std::string viaMid = fx.absDir + "/via_mid.cpp";
  CheckpointFile everyJournal(fx.absDir + "/../check_probe_stale_every.vycj");
  CheckpointFile elidedJournal(fx.absDir + "/../check_probe_stale_elided.vycj");
  AnalysisOptions every, elided;
  every.checkpointPath = everyJournal.path;
  elided.checkpointPath = elidedJournal.path;

  const Run firstEvery = runWith(compDb, files, every, /*elide=*/false);
  const Run firstElided = runWith(compDb, files, elided, /*elide=*/true);
  REQUIRE(filesWithPhase2Findings(firstEvery.diags).count(viaMid) == 0);
  CHECK(keysOf(firstElided.diags) == keysOf(firstEvery.diags));

  fx.write("mid.hpp", "#pragma once\n#include \"core.hpp\"\n");
  fx.write("unrelated_0.cpp", "int unrelated0() { return 100; }\n");
  const Run resumedEvery = runWith(compDb, files, every, /*elide=*/false);
  const Run resumedElided = runWith(compDb, files, elided, /*elide=*/true);
  REQUIRE(filesWithPhase2Findings(resumedEvery.diags).count(viaMid) == 1);
  CHECK(keysOf(resumedElided.diags) == keysOf(resumedEvery.diags));
  CHECK(resumedElided.report.tus == resumedEvery.report.tus);
}

TEST_CASE("Worker shards carry the probe; a shard without one is analyzed",
          "[CheckProbe][CheckIsolated]") {
  ProbeFixture fx;
  auto compDb = fx.db();
  const auto files = fx.files();

  AnalysisOptions plain;
  const Run expected = runWith(compDb, files, plain, /*elide=*/false);
  const size_t withFindings = filesWithPhase2Findings(expected.diags).size();

  // In-process stand-ins for `check --index-worker` / `--analyze-worker`.
  const auto runnerWith = [&](bool writeProbes) {
    return [&compDb, plain, writeProbes](
               uint8_t phase, const std::string &globalIndexPath,
               const std::vector<std::string> &batch,
               const std::string &shardPath, const std::string &) -> int {
      if (phase == CheckCheckpoint::kPhaseIndex) {
        std::vector<std::pair<std::string, CheckIndexPayload>> shards;
        std::vector<TuOutcome> outcomes;
        for (const auto &f : batch) {
          GlobalIndex shard;
          TuProbe probe;
          auto tool = makeClangTool(compDb, {f});
          IndexerActionFactory factory(shard);
          if (writeProbes)
            factory.setAfterIndexing([&](clang::ASTContext &context) {
              collectTuProbe(context, plain, probe);
            });
          outcomes.push_back(outcomeForToolStatus(tool.run(&factory)));
          shards.emplace_back(f, CheckIndexPayload::capture(shard));
          shards.back().second.probe = probe;
        }
        return writeCheckIndexShard(shardPath, shards, outcomes) ? 0 : 1;
      }
      GlobalIndex index;
      if (!readGlobalIndexFile(globalIndexPath, index))
        return 1;
      std::vector<std::pair<std::string, std::vector<Diagnostic>>> perTu;
      std::vector<TuOutcome> outcomes;
      for (const auto &f : batch) {
        std::vector<Diagnostic> local;
        auto tool = makeClangTool(compDb, {f});
        AnalyzerActionFactory factory(index, local, plain);
        outcomes.push_back(outcomeForToolStatus(tool.run(&factory)));
        perTu.emplace_back(f, std::move(local));
      }
      return writeCheckDiagShard(shardPath, perTu, outcomes) ? 0 : 1;
    };
  };

  AnalysisOptions isolated;
  isolated.workerCount = 2;

  isolated.isolatedRunner = runnerWith(/*writeProbes=*/true);
  const Run probed = runWith(compDb, files, isolated, /*elide=*/true);
  CHECK(keysOf(probed.diags) == keysOf(expected.diags));
  CHECK(probed.report.tus == expected.report.tus);
  CHECK(probed.report.secondParses == withFindings);

  // A shard whose writer collected no probe says nothing about its TUs.
  isolated.isolatedRunner = runnerWith(/*writeProbes=*/false);
  const Run unprobed = runWith(compDb, files, isolated, /*elide=*/true);
  CHECK(keysOf(unprobed.diags) == keysOf(expected.diags));
  CHECK(unprobed.report.secondParses == files.size());
}

TEST_CASE("A probe survives a shard round trip in searchable order",
          "[CheckProbe]") {
  TuProbe probe;
  probe.collected = true;
  probe.calls.push_back({"Lib::scale", {"Lib::V", "int"}, {"Lib::V", "double"}});
  probe.calls.push_back({"Lib::zero", {}, {}});
  probe.ctads.push_back({"Lib::Box", "Lib::Box<const char *>"});
  // Out of order and repeated, as a damaged file could hold them.
  probe.instantiations = {30, 10, 20, 10};
  probe.includedFiles = {7, 5, 5, 9};

  CheckIndexPayload payload;
  payload.probe = probe;
  const std::string path = "check_probe_roundtrip.shard";
  REQUIRE(writeCheckIndexShard(path, {{"a.cpp", payload}},
                               {TuOutcome{TuStatus::Indexed, ""}}));
  TuProbe back;
  REQUIRE(readCheckIndexShard(
      path, [&](const std::string &tu, const CheckIndexPayload &p) {
        CHECK(tu == "a.cpp");
        back = p.probe;
      }));
  std::remove(path.c_str());

  CHECK(back.collected);
  REQUIRE(back.calls.size() == 2);
  CHECK(back.calls[0].qualifiedName == "Lib::scale");
  CHECK(back.calls[0].resolvedParamTypes ==
        std::vector<std::string>{"Lib::V", "int"});
  CHECK(back.calls[0].argTypes == std::vector<std::string>{"Lib::V", "double"});
  CHECK(back.calls[1].argTypes.empty());
  REQUIRE(back.ctads.size() == 1);
  CHECK(back.ctads[0].deducedType == "Lib::Box<const char *>");
  CHECK(back.instantiations == std::vector<uint32_t>{10, 20, 30});
  CHECK(back.includedFiles == std::vector<uint64_t>{5, 7, 9});

  // The default payload holds no probe, and says so.
  REQUIRE(writeCheckIndexShard(path, {{"b.cpp", CheckIndexPayload{}}},
                               {TuOutcome{TuStatus::Indexed, ""}}));
  REQUIRE(readCheckIndexShard(
      path, [&](const std::string &, const CheckIndexPayload &p) {
        CHECK_FALSE(p.probe.collected);
      }));
  std::remove(path.c_str());
}

TEST_CASE("ProbeEvaluator clears a TU only when nothing could be reported",
          "[CheckProbe]") {
  GlobalIndex index;
  index.addFunctionOverload({"Lib::scale", "/p/core.hpp", {"Lib::V", "int"}, "void", 5});
  index.addFunctionOverload(
      {"Lib::scale", "/p/ext.hpp", {"Lib::V", "double"}, "void", 4});
  index.addDeductionGuide(
      {"Lib::Box", "/p/guide.hpp", {"const char *"}, "Lib::Box<Lib::Str>", 6});
  SpecializationEntry spec;
  spec.templateName = "Lib::Traits";
  spec.argsString = "int";
  spec.headerPath = "/p/spec.hpp";
  index.addSpecialization(spec);

  AnalysisOptions opts;
  const ProbeEvaluator evaluator(index, opts);

  const auto withFiles = [](TuProbe probe,
                            std::initializer_list<const char *> files) {
    probe.collected = true;
    for (const char *file : files)
      probe.includedFiles.push_back(TuProbe::fileHash(file));
    probe.normalize();
    return probe;
  };

  SECTION("a TU with no probe is analyzed") {
    CHECK(evaluator.needsAnalysis(TuProbe()));
  }
  SECTION("a probe that recorded nothing is clear") {
    CHECK_FALSE(evaluator.needsAnalysis(withFiles(TuProbe(), {})));
  }
  SECTION("a call an invisible overload wins") {
    TuProbe probe;
    probe.calls.push_back(
        {"Lib::scale", {"Lib::V", "int"}, {"Lib::V", "double"}});
    CHECK(evaluator.needsAnalysis(withFiles(probe, {"/p/core.hpp"})));
    // The better overload's header is one of the TU's files.
    CHECK_FALSE(evaluator.needsAnalysis(
        withFiles(probe, {"/p/core.hpp", "/p/ext.hpp"})));
  }
  SECTION("a call the resolved overload matches exactly") {
    TuProbe probe;
    probe.calls.push_back({"Lib::scale", {"Lib::V", "int"}, {"Lib::V", "int"}});
    CHECK_FALSE(evaluator.needsAnalysis(withFiles(probe, {"/p/core.hpp"})));
  }
  SECTION("a name with one overload, and a call with no arguments") {
    TuProbe probe;
    probe.calls.push_back({"Lib::other", {"int"}, {"double"}});
    probe.calls.push_back({"Lib::scale", {}, {}});
    CHECK_FALSE(evaluator.needsAnalysis(withFiles(probe, {"/p/core.hpp"})));
  }
  SECTION("a deduction an invisible guide changes") {
    TuProbe probe;
    probe.ctads.push_back({"Lib::Box", "Lib::Box<const char *>"});
    CHECK(evaluator.needsAnalysis(withFiles(probe, {"/p/core.hpp"})));
    CHECK_FALSE(evaluator.needsAnalysis(
        withFiles(probe, {"/p/core.hpp", "/p/guide.hpp"})));
    // The guide would deduce what the TU already has.
    TuProbe same;
    same.ctads.push_back({"Lib::Box", "Lib::Box<Lib::Str>"});
    CHECK_FALSE(evaluator.needsAnalysis(withFiles(same, {"/p/core.hpp"})));
  }
  SECTION("an instantiation an invisible specialization replaces") {
    TuProbe probe;
    probe.instantiations = {TuProbe::instantiationKey("Lib::Traits", "int")};
    CHECK(evaluator.needsAnalysis(withFiles(probe, {"/p/core.hpp"})));
    CHECK_FALSE(evaluator.needsAnalysis(
        withFiles(probe, {"/p/core.hpp", "/p/spec.hpp"})));
    TuProbe other;
    other.instantiations = {TuProbe::instantiationKey("Lib::Traits", "long")};
    CHECK_FALSE(evaluator.needsAnalysis(withFiles(other, {"/p/core.hpp"})));
  }
  SECTION("a disabled check asks nothing") {
    AnalysisOptions off;
    off.enableAdlDiag = false;
    const ProbeEvaluator quiet(index, off);
    TuProbe probe;
    probe.calls.push_back(
        {"Lib::scale", {"Lib::V", "int"}, {"Lib::V", "double"}});
    CHECK_FALSE(quiet.needsAnalysis(withFiles(probe, {"/p/core.hpp"})));
  }
}

TEST_CASE("An index-only run still parses a replayed TU again",
          "[CheckProbe][checkpoint]") {
  // The second phase has nothing to report, so a TU parsed in this run is
  // not parsed twice. One replayed from the journal is: its header changed,
  // which the journal cannot see.
  ProbeFixture fx;
  fx.write("mid.hpp", "#pragma once\n");
  fx.tu("via_mid.cpp", "#include \"mid.hpp\"\nint viaMid() { return 1; }\n");
  auto compDb = fx.db();
  const auto files = fx.files();
  const std::string viaMid = fx.absDir + "/via_mid.cpp";
  CheckpointFile journal(fx.absDir + "/../check_probe_index_only.vycj");
  AnalysisOptions opts;
  opts.enableAdlDiag = false;
  opts.enableCtadDiag = false;
  opts.enableSpecializationDiag = false;
  opts.enableOdrDiag = true;
  opts.checkpointPath = journal.path;
  const auto statusOf = [&](const Run &run) {
    for (const auto &[file, outcome] : run.report.tus)
      if (file == viaMid)
        return outcome.status;
    return TuStatus::Skipped;
  };
  CHECK(statusOf(runWith(compDb, files, opts, /*elide=*/true)) ==
        TuStatus::Indexed);

  fx.write("mid.hpp", "#pragma once\nint broken( { ;\n");
  fx.write("unrelated_0.cpp", "int unrelated0() { return 100; }\n");
  CHECK(statusOf(runWith(compDb, files, opts, /*elide=*/true)) ==
        TuStatus::Partial);
}

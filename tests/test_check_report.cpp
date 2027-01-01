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

// test_check_report.cpp — check's CI-gate report (check/Report.h):
// finding identity, inline suppressions, baselines, the changed-lines
// filter, the renderers, and the exit codes. The end-to-end CLI side
// (real binary, SARIF schema, execution-mode identity) is
// scripts/check-gate-check.py (ctest check_gate).

#include "vycor/callgraph/Utf8.h"
#include "vycor/check/Analyzer.h"
#include "vycor/check/CheckSet.h"
#include "vycor/check/Report.h"
#include "vycor/ext/Extensions.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/JSON.h"

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <string>
#include <vector>

using namespace vycor;

namespace {

const std::string kRoot = "/work/proj";

Diagnostic adlAt(const std::string &loc,
                 const std::string &resolved = "M::scale(M::V, int)",
                 const std::string &better = "M::scale(M::V, double)") {
  Diagnostic d;
  d.kind = Diagnostic::ADL_Fallback;
  d.callLocation = loc;
  d.resolvedDecl = resolved;
  d.betterDecl = better;
  d.missingHeader = kRoot + "/include/ext.hpp";
  d.message = "Fragile ADL resolution: " + better;
  return d;
}

FileReader readerFor(std::map<std::string, std::string> files) {
  return [files](const std::string &path, std::string &text) {
    auto it = files.find(path);
    if (it == files.end())
      return false;
    text = it->second;
    return true;
  };
}

std::string render(void (*fn)(const CheckRun &, llvm::raw_ostream &),
                   const CheckRun &run) {
  std::string out;
  llvm::raw_string_ostream os(out);
  fn(run, os);
  os.flush();
  return out;
}

} // namespace

// ---- finding identity -------------------------------------------------------

TEST_CASE("Every built-in check maps to a kind, a severity, and a help page",
          "[CheckReport]") {
  for (const auto &info : builtinChecks())
    CHECK(checkHelpUri(info.name) ==
          "https://github.com/bearbones/vycor-cpp/blob/main/docs/checks/" +
              info.name + ".md");
  CHECK(checkSeverity("odr-violations") == Severity::Error);
  CHECK(checkSeverity("adl-visibility") == Severity::Warning);
  CHECK(checkSeverity("dead-code") == Severity::Note);
  CHECK(checkSeverity("some-org-check") == Severity::Warning);
  CHECK(checkHelpUri("some-org-check").empty());

  // checkNameOf only names known checks (or the org check's own name).
  for (int k = Diagnostic::ADL_Fallback; k < Diagnostic::Custom; ++k) {
    Diagnostic d;
    d.kind = static_cast<Diagnostic::Kind>(k);
    bool known = false;
    for (const auto &info : builtinChecks())
      known |= info.name == checkNameOf(d);
    CHECK(known);
    CHECK(std::string(diagnosticKindName(d.kind)) != "Unknown");
  }
  Diagnostic custom;
  custom.kind = Diagnostic::Custom;
  custom.checkName = "myorg-no-legacy";
  CHECK(checkNameOf(custom) == "myorg-no-legacy");
}

TEST_CASE("Fingerprints ignore line numbers and follow the entities",
          "[CheckReport]") {
  auto fp = [](const Diagnostic &d) {
    auto findings = buildFindings({d}, kRoot);
    REQUIRE(findings.size() == 1);
    return findings[0].fingerprint;
  };
  const std::string base = fp(adlAt(kRoot + "/src/use.cpp:4:3"));
  CHECK(base.size() == 16);

  SECTION("unrelated lines inserted above: same fingerprint") {
    CHECK(fp(adlAt(kRoot + "/src/use.cpp:9:3")) == base);
    CHECK(fp(adlAt(kRoot + "/src/use.cpp:9:7")) == base);
  }
  SECTION("a different entity: a different fingerprint") {
    CHECK(fp(adlAt(kRoot + "/src/use.cpp:4:3", "M::scale(M::W, int)")) !=
          base);
    CHECK(fp(adlAt(kRoot + "/src/use.cpp:4:3", "M::scale(M::V, int)",
                   "M::scale(M::V, float)")) != base);
  }
  SECTION("another file: a different fingerprint") {
    CHECK(fp(adlAt(kRoot + "/src/other.cpp:4:3")) != base);
  }
  SECTION("the same project under another root: the same fingerprint") {
    Diagnostic moved = adlAt("/elsewhere/proj/src/use.cpp:4:3");
    moved.missingHeader = "/elsewhere/proj/include/ext.hpp";
    auto findings = buildFindings({moved}, "/elsewhere/proj");
    REQUIRE(findings.size() == 1);
    CHECK(findings[0].fingerprint == base);
    CHECK(findings[0].file == "src/use.cpp");
  }
  SECTION("entities, when a check sets them, are the identity") {
    Diagnostic odr;
    odr.kind = Diagnostic::ODR_DuplicateDefinition;
    odr.callLocation = kRoot + "/a.hpp:3";
    odr.entities = {"dup|int ()|f"};
    odr.message = "ODR violation: 'dup' has 2 definitions (a.hpp:3, b.hpp:7)";
    Diagnostic moved = odr;
    moved.callLocation = kRoot + "/a.hpp:30";
    moved.message = "ODR violation: 'dup' has 3 definitions (a.hpp:30, ...)";
    CHECK(fp(odr) == fp(moved));
    moved.entities = {"dup2|int ()|f"};
    CHECK(fp(odr) != fp(moved));
  }
  SECTION("with no entity field, the message minus line references") {
    Diagnostic org;
    org.kind = Diagnostic::Custom;
    org.checkName = "myorg-check";
    org.callLocation = kRoot + "/a.cpp:3:1";
    org.message = "bad call to f() declared at b.hpp:12:4";
    Diagnostic moved = org;
    moved.callLocation = kRoot + "/a.cpp:30:1";
    moved.message = "bad call to f() declared at b.hpp:99:4";
    CHECK(fp(org) == fp(moved));
    moved.message = "bad call to g() declared at b.hpp:99:4";
    CHECK(fp(org) != fp(moved));
  }
  SECTION("with no entity field, paths under the root in the message are "
          "relative") {
    Diagnostic org;
    org.kind = Diagnostic::Custom;
    org.checkName = "myorg-check";
    org.callLocation = kRoot + "/a.cpp:3:1";
    org.message = "bad call to f() declared at " + kRoot + "/b.hpp:12:4";
    Diagnostic moved = org;
    moved.callLocation = "/elsewhere/proj/a.cpp:3:1";
    moved.message = "bad call to f() declared at /elsewhere/proj/b.hpp:12:4";
    auto here = buildFindings({org}, kRoot);
    auto there = buildFindings({moved}, "/elsewhere/proj");
    REQUIRE(here.size() == 1);
    REQUIRE(there.size() == 1);
    CHECK(here[0].fingerprint == there[0].fingerprint);
  }
}

TEST_CASE("Findings in a sibling directory keep their own file identity",
          "[CheckReport]") {
  // Both paths start with the project root, but only one is under it.
  const std::string sibling = kRoot + "-src/use.cpp";
  auto findings = buildFindings({adlAt(kRoot + "/src/use.cpp:4:3"),
                                 adlAt(sibling + ":4:3")},
                                kRoot);
  REQUIRE(findings.size() == 2);
  CHECK(findings[0].file == sibling);
  CHECK(findings[1].file == "src/use.cpp");
  CHECK(findings[0].fingerprint != findings[1].fingerprint);
}

TEST_CASE("buildFindings sorts and merges duplicates; identical findings "
          "share a fingerprint",
          "[CheckReport]") {
  std::vector<Diagnostic> diags = {
      adlAt(kRoot + "/src/use.cpp:20:3"),
      adlAt(kRoot + "/src/use.cpp:4:3"),
      adlAt(kRoot + "/src/use.cpp:4:3"), // the same header finding, twice
      adlAt("/outside/x.cpp:1:1"),
  };
  Diagnostic noCol;
  noCol.kind = Diagnostic::HeaderStatic_Duplicated;
  noCol.callLocation = kRoot + "/include/state.hpp:7";
  noCol.entities = {"counter"};
  noCol.message = "Header-static duplication";
  diags.push_back(noCol);

  auto findings = buildFindings(diags, kRoot);
  REQUIRE(findings.size() == 4);
  CHECK(findings[0].file == "/outside/x.cpp");
  CHECK(findings[1].file == "include/state.hpp");
  CHECK(findings[1].line == 7);
  CHECK(findings[1].column == 0);
  CHECK(findings[1].check == "header-static-duplication");
  CHECK(findings[2].file == "src/use.cpp");
  CHECK(findings[2].line == 4);
  CHECK(findings[2].column == 3);
  CHECK(findings[3].line == 20);
  // The two calls in use.cpp share an identity, so a fingerprint: it names
  // a kind of finding, and the baseline counts how many carry it (no
  // line-ordered suffix that an insertion above would renumber).
  CHECK(findings[3].fingerprint == findings[2].fingerprint);
  CHECK(findings[2].severity == Severity::Warning);
  CHECK(findings[2].kind == "ADL_Fallback");
}

// ---- suppressions -------------------------------------------------------

TEST_CASE("Inline suppressions: same line, line above, lists, and '*'",
          "[CheckReport]") {
  auto parsed = parseSuppressions(
      "int a; // vycor: ignore[adl-visibility]\n"
      "/* vycor:ignore[ dead-code , odr-violations ] */\n"
      "// vycor: ignore[*]\n"
      "const char *s = \"vycor: ignore[adl-visibility]\";\n"
      "// vycor: ignore[]\n",
      "/p/a.cpp", "a.cpp");
  REQUIRE(parsed.size() == 3);
  CHECK(parsed[0].line == 1);
  CHECK(parsed[0].checks == std::vector<std::string>{"adl-visibility"});
  CHECK(parsed[1].checks ==
        std::vector<std::string>{"dead-code", "odr-violations"});
  CHECK(parsed[2].checks == std::vector<std::string>{"*"});

  std::string use = "void use() {\n"                         // 1
                    "  // vycor: ignore[adl-visibility]\n"   // 2
                    "  scale(v, 3.14);\n"                    // 3
                    "  scale(v, 2.5); // vycor: ignore[*]\n" // 4
                    "\n"                                     // 5
                    "  // vycor: ignore[adl-visibility]\n"   // 6
                    "\n"                                     // 7
                    "  scale(v, 1.5);\n"                     // 8
                    "  // vycor: ignore[dead-code]\n"        // 9
                    "  scale(v, 0.5);\n"                     // 10
                    "}\n";
  std::vector<Diagnostic> diags;
  for (const char *loc : {":3:3", ":4:3", ":8:3", ":10:3"})
    diags.push_back(adlAt(kRoot + "/use.cpp" + loc));
  auto findings = buildFindings(diags, kRoot);
  std::vector<Suppression> unused;
  size_t removed = applyInlineSuppressions(
      findings, {kRoot + "/other.cpp"}, kRoot, unused,
      readerFor({{kRoot + "/use.cpp", use},
                 {kRoot + "/other.cpp", "// vycor: ignore[ctad-visibility]\n"}}));
  CHECK(removed == 2);
  REQUIRE(findings.size() == 2);
  CHECK(findings[0].line == 8);  // the suppression is two lines up
  CHECK(findings[1].line == 10); // a different check is named
  REQUIRE(unused.size() == 3);
  CHECK(unused[0].file == "other.cpp");
  CHECK(unused[1].file == "use.cpp");
  CHECK(unused[1].line == 6);
  CHECK(unused[2].line == 9);
}

// ---- baseline -----------------------------------------------------------

TEST_CASE("Baseline: round trip, new findings, and stale entries",
          "[CheckReport]") {
  auto findings = buildFindings({adlAt(kRoot + "/a.cpp:4:3"),
                                 adlAt(kRoot + "/b.cpp:4:3")},
                                kRoot);
  std::string text;
  {
    // The file shape writeBaselineFile writes.
    llvm::json::Array list;
    for (const auto &f : findings)
      list.push_back(llvm::json::Object{{"fingerprint", f.fingerprint},
                                        {"check", f.check},
                                        {"file", f.file},
                                        {"message", f.message}});
    text = llvm::formatv(
               "{0}", llvm::json::Value(llvm::json::Object{
                          {"version", 1}, {"findings", std::move(list)}}))
               .str();
  }
  std::vector<BaselineEntry> baseline;
  std::string error;
  REQUIRE(parseBaseline(text, baseline, error));
  REQUIRE(baseline.size() == 2);

  SECTION("everything baselined: nothing reported, nothing stale") {
    auto current = findings;
    std::vector<BaselineEntry> stale;
    CHECK(applyBaseline(current, baseline, stale) == 2);
    CHECK(current.empty());
    CHECK(stale.empty());
  }
  SECTION("a new finding is reported, a fixed one is stale") {
    auto current = buildFindings({adlAt(kRoot + "/a.cpp:40:3"),
                                  adlAt(kRoot + "/c.cpp:4:3")},
                                 kRoot);
    std::vector<BaselineEntry> stale;
    CHECK(applyBaseline(current, baseline, stale) == 1);
    REQUIRE(current.size() == 1);
    CHECK(current[0].file == "c.cpp");
    REQUIRE(stale.size() == 1);
    CHECK(stale[0].file == "b.cpp");
  }
  SECTION("malformed baselines are refused") {
    CHECK_FALSE(parseBaseline("[]", baseline, error));
    CHECK_FALSE(parseBaseline("{\"version\": 3, \"findings\": []}", baseline,
                              error));
    CHECK_FALSE(parseBaseline("{\"version\": 1}", baseline, error));
    CHECK_FALSE(parseBaseline("{\"version\": 1, \"findings\": [{}]}",
                              baseline, error));
    CHECK_FALSE(parseBaseline("not json", baseline, error));
  }
}

// ---- changed lines ------------------------------------------------------

TEST_CASE("The changed-lines filter keeps findings inside changed hunks",
          "[CheckReport]") {
  auto ranges = parseUnifiedDiff("diff --git a/src/use.cpp b/src/use.cpp\n"
                                 "--- a/src/use.cpp\n+++ b/src/use.cpp\n"
                                 "@@ -4,1 +4,2 @@\n-x\n+y\n+z\n"
                                 "@@ -20,2 +21,0 @@\n-a\n-b\n");
  auto findings = buildFindings({adlAt(kRoot + "/src/use.cpp:3:1"),
                                 adlAt(kRoot + "/src/use.cpp:5:1"),
                                 adlAt(kRoot + "/src/use.cpp:22:1"),
                                 adlAt(kRoot + "/src/use.cpp:30:1"),
                                 adlAt(kRoot + "/other/use.cpp:5:1"),
                                 adlAt(kRoot + "/xsrc/use.cpp:5:1")},
                                kRoot);
  CHECK(filterToChangedLines(findings, ranges) == 4);
  REQUIRE(findings.size() == 2);
  CHECK(findings[0].line == 5);  // in the added lines 4-5
  CHECK(findings[1].line == 22); // next to the deletion after line 21
  CHECK(findings[0].file == "src/use.cpp");
}

// ---- rendering and exit codes -------------------------------------------

TEST_CASE("Text output names the check; 'no issues found' needs every TU",
          "[CheckReport]") {
  CheckRun run;
  run.projectRoot = kRoot;
  run.tus = {{kRoot + "/a.cpp", {TuStatus::Indexed, ""}}};
  CHECK(render(renderText, run) == "check: no issues found.\n");

  run.tus.push_back({kRoot + "/b.cpp", {TuStatus::Partial, "parse errors"}});
  CHECK(render(renderText, run).empty());

  run.findings = buildFindings({adlAt(kRoot + "/a.cpp:4:3")}, kRoot);
  CHECK(render(renderText, run) ==
        "a.cpp:4:3: [adl-visibility] Fragile ADL resolution: "
        "M::scale(M::V, double)\n");

  std::string summary = render(renderSummary, run);
  CHECK(summary.find("2 TU(s): 1 analyzed, 1 failed") != std::string::npos);
  CHECK(summary.find("failed: b.cpp (partial: parse errors)") !=
        std::string::npos);
}

TEST_CASE("Exit codes: parse failures, then findings at --fail-on",
          "[CheckReport]") {
  CheckRun run;
  run.projectRoot = kRoot;
  run.tus = {{kRoot + "/a.cpp", {TuStatus::Indexed, ""}}};
  std::optional<Severity> any = Severity::Note;
  CHECK(checkExitCode(run, any, false) == kCheckExitClean);

  run.findings = buildFindings({adlAt(kRoot + "/a.cpp:4:3")}, kRoot);
  CHECK(checkExitCode(run, any, false) == kCheckExitFindings);
  CHECK(checkExitCode(run, Severity::Warning, false) == kCheckExitFindings);
  CHECK(checkExitCode(run, Severity::Error, false) == kCheckExitClean);
  CHECK(checkExitCode(run, std::nullopt, false) == kCheckExitClean);

  run.tus.push_back({kRoot + "/b.cpp", {TuStatus::TimedOut, "worker timed out"}});
  CHECK(checkExitCode(run, any, false) == kCheckExitParseFailures);
  CHECK(checkExitCode(run, any, true) == kCheckExitFindings);

  std::optional<Severity> parsed;
  CHECK(parseFailOn("none", parsed));
  CHECK(!parsed);
  CHECK(parseFailOn("error", parsed));
  CHECK(parsed == Severity::Error);
  CHECK_FALSE(parseFailOn("fatal", parsed));
}

TEST_CASE("JSON and SARIF carry fingerprints, rules, and TU outcomes",
          "[CheckReport]") {
  CheckRun run;
  run.projectRoot = kRoot;
  run.tus = {{kRoot + "/a.cpp", {TuStatus::Indexed, ""}},
             {kRoot + "/b c.cpp", {TuStatus::Partial, "parse errors"}}};
  run.checks = {"adl-visibility", "dead-code"};
  run.findings = buildFindings({adlAt(kRoot + "/a.cpp:4:3")}, kRoot);

  auto json = llvm::json::parse(render(renderJson, run));
  REQUIRE(bool(json));
  const auto *doc = json->getAsObject();
  CHECK(doc->getObject("summary")->getInteger("failed") == 1);
  CHECK((*doc->getArray("tus"))[1].getAsObject()->getString("status") ==
        "partial");
  const auto *f = (*doc->getArray("findings"))[0].getAsObject();
  CHECK(f->getString("check") == "adl-visibility");
  CHECK(f->getString("fingerprint") == run.findings[0].fingerprint);

  auto sarif = llvm::json::parse(render(renderSarif, run));
  REQUIRE(bool(sarif));
  const auto *sarifRun =
      (*sarif->getAsObject()->getArray("runs"))[0].getAsObject();
  const auto *rules =
      sarifRun->getObject("tool")->getObject("driver")->getArray("rules");
  REQUIRE(rules->size() == 2);
  CHECK((*rules)[1].getAsObject()->getString("id") == "dead-code");
  const auto *result = (*sarifRun->getArray("results"))[0].getAsObject();
  CHECK(result->getInteger("ruleIndex") == 0);
  CHECK(result->getObject("partialFingerprints")
            ->getString("vycorFingerprint/v1") == run.findings[0].fingerprint);
  const auto *notification =
      (*(*sarifRun->getArray("invocations"))[0]
            .getAsObject()
            ->getArray("toolExecutionNotifications"))[0]
          .getAsObject();
  const auto *loc = (*notification->getArray("locations"))[0]
                        .getAsObject()
                        ->getObject("physicalLocation")
                        ->getObject("artifactLocation");
  CHECK(loc->getString("uri") == "b%20c.cpp"); // percent-encoded
  CHECK(loc->getString("uriBaseId") == "%SRCROOT%");
}

// ---- organization checks ------------------------------------------------

namespace {

struct RegistryReset {
  RegistryReset() { ExtensionRegistry::instance().clear(); }
  ~RegistryReset() { ExtensionRegistry::instance().clear(); }
};

// An organization check that does not fill checkName: the analyzer
// attributes its diagnostics to name() anyway.
class NoLegacyCallCheck : public Check {
public:
  explicit NoLegacyCallCheck(std::string name) : name_(std::move(name)) {}
  std::string name() const override { return name_; }
  void checkTU(clang::ASTContext &context, const GlobalIndex &,
               std::vector<Diagnostic> &out) override {
    for (auto *decl : context.getTranslationUnitDecl()->decls()) {
      auto *fn = llvm::dyn_cast<clang::FunctionDecl>(decl);
      if (!fn || fn->getNameAsString() != "legacy_alloc")
        continue;
      Diagnostic diag;
      diag.kind = Diagnostic::Custom;
      diag.callLocation = "/work/proj/src/mem.cpp:2:1";
      diag.entities = {"legacy_alloc"};
      diag.message = "legacy_alloc is banned";
      out.push_back(std::move(diag));
    }
  }

private:
  std::string name_;
};

std::vector<Diagnostic> analyzeWithOrgCheck(const std::string &checkName) {
  ExtensionRegistry::instance().clear();
  ExtensionRegistry::instance().addCheck(
      [checkName] { return std::make_unique<NoLegacyCallCheck>(checkName); });
  GlobalIndex index;
  std::vector<Diagnostic> diagnostics;
  REQUIRE(clang::tooling::runToolOnCodeWithArgs(
      std::make_unique<AnalyzerAction>(index, diagnostics, AnalysisOptions{}),
      "void legacy_alloc();\n", {"-std=c++17"}, "mem.cpp"));
  return diagnostics;
}

} // namespace

TEST_CASE("Organization checks inherit check name, fingerprint, and SARIF "
          "rule through name()",
          "[CheckReport][Extensions]") {
  RegistryReset reset;
  auto diags = analyzeWithOrgCheck("myorg-no-legacy-alloc");
  REQUIRE(diags.size() == 1);
  CHECK(diags[0].checkName == "myorg-no-legacy-alloc");

  CheckRun run;
  run.projectRoot = kRoot;
  run.tus = {{kRoot + "/src/mem.cpp", {TuStatus::Indexed, ""}}};
  run.checks = {"adl-visibility", "myorg-no-legacy-alloc"};
  run.findings = buildFindings(diags, kRoot);
  REQUIRE(run.findings.size() == 1);
  const auto &finding = run.findings[0];
  CHECK(finding.check == "myorg-no-legacy-alloc");
  CHECK(finding.kind == "Custom");
  CHECK(finding.severity == Severity::Warning);
  CHECK(finding.fingerprint ==
        findingFingerprint("myorg-no-legacy-alloc", "Custom", "src/mem.cpp",
                           {"legacy_alloc"}));
  CHECK(render(renderText, run) ==
        "src/mem.cpp:2:1: [myorg-no-legacy-alloc] legacy_alloc is banned\n");

  auto sarif = llvm::json::parse(render(renderSarif, run));
  REQUIRE(bool(sarif));
  const auto *sarifRun =
      (*sarif->getAsObject()->getArray("runs"))[0].getAsObject();
  const auto *rules =
      sarifRun->getObject("tool")->getObject("driver")->getArray("rules");
  REQUIRE(rules->size() == 2);
  const auto *rule = (*rules)[1].getAsObject();
  CHECK(rule->getString("id") == "myorg-no-legacy-alloc");
  CHECK(!rule->getString("helpUri")); // no upstream page for an org check
  CHECK(rule->getObject("defaultConfiguration")->getString("level") ==
        "warning");
  const auto *result = (*sarifRun->getArray("results"))[0].getAsObject();
  CHECK(result->getString("ruleId") == "myorg-no-legacy-alloc");
  CHECK(result->getInteger("ruleIndex") == 1);

  // Renaming the check renames the rule and changes the fingerprint.
  auto renamed = buildFindings(analyzeWithOrgCheck("myorg-renamed"), kRoot);
  REQUIRE(renamed.size() == 1);
  CHECK(renamed[0].check == "myorg-renamed");
  CHECK(renamed[0].fingerprint != finding.fingerprint);
}

// ---- review follow-ups -------------------------------------------------------

TEST_CASE("A trailing suppression covers its own line only",
          "[CheckReport]") {
  std::string use = "void use() {\n"                                    // 1
                    "  scale(v, 2.5); // vycor: ignore[adl-visibility]\n" // 2
                    "  scale(v, 3.14);\n"                               // 3
                    "  /* vycor: ignore[adl-visibility] */\n"           // 4
                    "  scale(v, 1.5);\n"                                // 5
                    "}\n";
  auto parsed = parseSuppressions(use, kRoot + "/use.cpp", "use.cpp");
  REQUIRE(parsed.size() == 2);
  std::vector<Diagnostic> diags;
  for (const char *loc : {":2:3", ":3:3", ":5:3"})
    diags.push_back(adlAt(kRoot + "/use.cpp" + loc));
  auto findings = buildFindings(diags, kRoot);
  std::vector<Suppression> unused;
  CHECK(applyInlineSuppressions(findings, {}, kRoot, unused,
                                readerFor({{kRoot + "/use.cpp", use}})) == 2);
  REQUIRE(findings.size() == 1);
  CHECK(findings[0].line == 3);
  CHECK(unused.empty());
}

TEST_CASE("The enclosing function is part of a call-site finding's identity",
          "[CheckReport]") {
  auto fp = [](const std::string &loc, const std::string &scope) {
    Diagnostic d = adlAt(kRoot + "/src/use.cpp" + loc);
    d.scope = scope;
    auto findings = buildFindings({d}, kRoot);
    REQUIRE(findings.size() == 1);
    return findings[0].fingerprint;
  };
  CHECK(fp(":4:3", "c:@F@use#") == fp(":40:3", "c:@F@use#"));
  CHECK(fp(":4:3", "c:@F@use#") != fp(":4:3", "c:@F@use_too#"));
  CHECK(fp(":4:3", "c:@F@use#") != fp(":4:3", ""));
}

TEST_CASE("The baseline is a multiset of fingerprints", "[CheckReport]") {
  // Two identical findings (the same fragile call twice in one function).
  auto twice = buildFindings({adlAt(kRoot + "/use.cpp:6:3"),
                              adlAt(kRoot + "/use.cpp:7:3")},
                             kRoot);
  REQUIRE(twice.size() == 2);
  const std::string fp = twice[0].fingerprint;

  std::string path = "check_report_baseline.json";
  std::string error;
  REQUIRE(writeBaselineFile(path, twice, error));
  std::vector<BaselineEntry> baseline;
  REQUIRE(readBaselineFile(path, baseline, error));
  std::remove(path.c_str());
  REQUIRE(baseline.size() == 1);
  CHECK(baseline[0].fingerprint == fp);
  CHECK(baseline[0].count == 2);

  SECTION("a third copy above the baselined two is new") {
    auto current = buildFindings({adlAt(kRoot + "/use.cpp:4:3"),
                                  adlAt(kRoot + "/use.cpp:7:3"),
                                  adlAt(kRoot + "/use.cpp:8:3")},
                                 kRoot);
    std::vector<BaselineEntry> stale;
    CHECK(applyBaseline(current, baseline, stale) == 2);
    CHECK(current.size() == 1);
    CHECK(stale.empty());
  }
  SECTION("under a changed-lines filter, the copy on a changed line is the "
          "one reported") {
    auto ranges = parseUnifiedDiff("--- a/use.cpp\n+++ b/use.cpp\n"
                                   "@@ -3,0 +4,1 @@\n+  scale(v, 2.5);\n");
    auto current = buildFindings({adlAt(kRoot + "/use.cpp:4:3"),
                                  adlAt(kRoot + "/use.cpp:7:3"),
                                  adlAt(kRoot + "/use.cpp:8:3")},
                                 kRoot);
    std::vector<BaselineEntry> stale;
    CHECK(applyBaseline(current, baseline, stale, &ranges) == 2);
    CHECK(filterToChangedLines(current, ranges) == 0);
    REQUIRE(current.size() == 1);
    CHECK(current[0].line == 4);
  }
  SECTION("one copy removed: one stale occurrence") {
    auto current = buildFindings({adlAt(kRoot + "/use.cpp:6:3")}, kRoot);
    std::vector<BaselineEntry> stale;
    CHECK(applyBaseline(current, baseline, stale) == 1);
    CHECK(current.empty());
    REQUIRE(stale.size() == 1);
    CHECK(stale[0].count == 1);
    CHECK(staleBaselineCount(stale) == 1);
  }
  SECTION("a version-1 baseline: suffixes dropped, entries counted") {
    std::string v1 = "{\"version\": 1, \"findings\": ["
                     "{\"fingerprint\": \"" + fp + "\"},"
                     "{\"fingerprint\": \"" + fp + "-1\"}]}";
    std::vector<BaselineEntry> old;
    REQUIRE(parseBaseline(v1, old, error));
    REQUIRE(old.size() == 1);
    CHECK(old[0].fingerprint == fp);
    CHECK(old[0].count == 2);
  }
  SECTION("a count below 1 or an unknown version is refused") {
    std::vector<BaselineEntry> bad;
    CHECK_FALSE(parseBaseline("{\"version\": 2, \"findings\": "
                              "[{\"fingerprint\": \"x\", \"count\": 0}]}",
                              bad, error));
    CHECK_FALSE(parseBaseline("{\"version\": 3, \"findings\": []}", bad,
                              error));
  }
}

TEST_CASE("Repo-relative paths by default and --absolute-paths opt-in",
          "[CheckReport]") {
  Diagnostic d = adlAt(kRoot + "/src/use.cpp:4:3");
  d.message = "Fragile ADL resolution at " + kRoot + "/src/use.cpp:4:3: "
              "better candidate in " + kRoot + "/include/ext.hpp:9";

  auto relFindings = buildFindings({d}, kRoot, /*absolutePaths=*/false);
  auto absFindings = buildFindings({d}, kRoot, /*absolutePaths=*/true);
  REQUIRE(relFindings.size() == 1);
  REQUIRE(absFindings.size() == 1);

  CHECK(relFindings[0].file == "src/use.cpp");
  CHECK(relFindings[0].message ==
        "Fragile ADL resolution at src/use.cpp:4:3: "
        "better candidate in include/ext.hpp:9");
  CHECK(absFindings[0].file == kRoot + "/src/use.cpp");
  CHECK(absFindings[0].message == d.message);
  // Fingerprints stay repo-relative under --absolute-paths.
  CHECK(relFindings[0].fingerprint == absFindings[0].fingerprint);

  CheckRun absRun;
  absRun.projectRoot = kRoot;
  absRun.absolutePaths = true;
  absRun.tus = {{kRoot + "/src/use.cpp", {TuStatus::Partial, "parse errors"}}};
  absRun.findings = absFindings;
  CHECK(render(renderText, absRun).find(kRoot + "/src/use.cpp:4:3:") == 0);
  CHECK(render(renderSummary, absRun)
            .find("failed: " + kRoot + "/src/use.cpp") != std::string::npos);

  // inferProjectRoot honors explicit root and common source prefix.
  CHECK(inferProjectRoot("/custom/root", "", {}, kRoot) == "/custom/root");
  CHECK(inferProjectRoot("", "/ext/repo/build",
                         {"/ext/repo/src/a.cpp", "/ext/repo/test/b.cpp"},
                         "/unrelated/cwd") == "/ext/repo");
  CHECK(inferProjectRoot("", "/ext/repo/build",
                         {"/ext/repo/src/a.cpp"},
                         "/unrelated/cwd") == "/ext/repo");
  // Out-of-tree scratch build directories must not collapse the project root
  // above the source repository root.
  CHECK(inferProjectRoot("", "/scratch/out-of-tree/build",
                         {"/ext/repo/src/a.cpp", "/ext/repo/test/b.cpp"},
                         "/unrelated/cwd") == "/ext/repo");
  CHECK(inferProjectRoot("", "/ext/build-repo",
                         {"/ext/repo/src/a.cpp", "/ext/repo/test/b.cpp"},
                         "/unrelated/cwd") == "/ext/repo");

  // Symlinked projectRoot: canonical paths under real_path(projectRoot) are
  // relativized and stripped cleanly.
  llvm::SmallString<256> tmpDir;
  if (!llvm::sys::fs::createUniqueDirectory("vycor-symlink-test", tmpDir)) {
    std::string realRepo = (llvm::Twine(tmpDir) + "/real_repo").str();
    std::string symRepo = (llvm::Twine(tmpDir) + "/sym_repo").str();
    llvm::sys::fs::create_directories(realRepo + "/src");
    llvm::SmallString<256> canonRealRepo;
    if (!llvm::sys::fs::real_path(realRepo, canonRealRepo))
      realRepo = std::string(canonRealRepo);
    if (!llvm::sys::fs::create_link(realRepo, symRepo)) {
      Diagnostic symDiag = adlAt(realRepo + "/src/use.cpp:4:3");
      symDiag.message = "In " + realRepo + "/src/use.cpp:4:3";
      auto symFindings = buildFindings({symDiag}, symRepo, /*absolutePaths=*/false);
      REQUIRE(symFindings.size() == 1);
      CHECK(symFindings[0].file == "src/use.cpp");
      CHECK(symFindings[0].message == "In src/use.cpp:4:3");
    }
    llvm::sys::fs::remove_directories(tmpDir);
  }
}

TEST_CASE("vycor-disable-next-line and vycor-disable-line suppress findings",
          "[CheckReport]") {
  std::string code =
      "// vycor-disable-next-line exception-escape\n"           // 1
      "void safeApi() noexcept { mid(); }\n"                    // 2
      "void other() noexcept { mid(); } "                       // 3
      "// vycor-disable-line exception-escape\n"
      "void unsuppressed() noexcept { mid(); }\n";              // 4
  auto parsed = parseSuppressions(code, kRoot + "/root.cpp", "root.cpp");
  REQUIRE(parsed.size() == 2);
  CHECK(parsed[0].line == 1);
  CHECK(parsed[0].ownLine);
  CHECK(parsed[0].checks == std::vector<std::string>{"exception-escape"});
  CHECK(parsed[1].line == 3);
  CHECK_FALSE(parsed[1].ownLine);
  CHECK(parsed[1].checks == std::vector<std::string>{"exception-escape"});

  std::vector<Diagnostic> diags;
  for (const char *loc : {":2", ":3", ":4"}) {
    Diagnostic d;
    d.kind = Diagnostic::Exception_Escape;
    d.callLocation = kRoot + "/root.cpp" + loc;
    d.entities = {std::string("fn") + loc};
    d.message = "Exception escape";
    diags.push_back(std::move(d));
  }
  auto findings = buildFindings(diags, kRoot);
  std::vector<Suppression> unused;
  CHECK(applyInlineSuppressions(findings, {}, kRoot, unused,
                                readerFor({{kRoot + "/root.cpp", code}})) == 2);
  REQUIRE(findings.size() == 1);
  CHECK(findings[0].line == 4);
  CHECK(unused.empty());
}

TEST_CASE("Non-UTF-8 bytes in paths, messages, and suppressions round-trip "
          "through JSON, SARIF, and baselines without U+FFFD",
          "[CheckReport]") {
  const std::string fileE9 = "src/a\xe9.cpp";
  const std::string fileE8 = "src/a\xe8.cpp";
  const std::string rawMsg = "Fragile ADL resolution in caf\xe9";
  const std::string rawDetail = "bad token \xf1";
  const std::string rawCheck = "org-\xe9";

  Diagnostic d1 = adlAt(kRoot + "/" + fileE9 + ":4:3");
  d1.message = rawMsg;
  Diagnostic d2 = adlAt(kRoot + "/" + fileE8 + ":7:3");
  d2.kind = Diagnostic::Custom;
  d2.checkName = rawCheck;
  d2.entities = {"sym\xe8"};
  d2.message = rawMsg;

  CheckRun run;
  run.projectRoot = kRoot;
  run.tus = {{kRoot + "/" + fileE9, {TuStatus::Indexed, ""}},
             {kRoot + "/" + fileE8, {TuStatus::Partial, rawDetail}}};
  run.checks = {"adl-visibility", rawCheck};
  run.findings = buildFindings({d1, d2}, kRoot);
  run.reportUnusedSuppressions = true;
  run.unusedSuppressions = parseSuppressions(
      "// vycor: ignore[" + rawCheck + "]\n", kRoot + "/" + fileE9, fileE9);
  REQUIRE(run.unusedSuppressions.size() == 1);

  llvm::SmallString<256> tmpBase;
  REQUIRE_FALSE(
      llvm::sys::fs::createTemporaryFile("vycor-baseline-utf8", "json", tmpBase));
  const std::string basePath = std::string(tmpBase);
  std::string error;
  REQUIRE(writeBaselineFile(basePath, {run.findings[1]}, error));
  std::vector<BaselineEntry> loadedBase;
  REQUIRE(readBaselineFile(basePath, loadedBase, error));
  llvm::sys::fs::remove(basePath);
  REQUIRE(loadedBase.size() == 1);
  CHECK(loadedBase[0].file == fileE9);
  CHECK(loadedBase[0].message == rawMsg);

  run.baselineUsed = true;
  run.staleBaseline = loadedBase;

  const std::string jsonText = render(renderJson, run);
  CHECK(jsonText.find("\xef\xbf\xbd") == std::string::npos);
  auto json = llvm::json::parse(jsonText);
  REQUIRE(bool(json));
  const auto *doc = json->getAsObject();
  const auto *tus = doc->getArray("tus");
  REQUIRE(tus->size() == 2);
  const std::string tu0 =
      fromIndexText(*(*tus)[0].getAsObject()->getString("file"));
  const std::string tu1 =
      fromIndexText(*(*tus)[1].getAsObject()->getString("file"));
  CHECK(tu0 != tu1);
  CHECK(tu0 == fileE9);
  CHECK(tu1 == fileE8);
  CHECK(fromIndexText(*(*tus)[1].getAsObject()->getString("detail")) ==
        rawDetail);

  const auto *jFindings = doc->getArray("findings");
  REQUIRE(jFindings->size() == 2);
  CHECK(fromIndexText(*(*jFindings)[0].getAsObject()->getString("file")) ==
        fileE8);
  CHECK(fromIndexText(*(*jFindings)[0].getAsObject()->getString("check")) ==
        rawCheck);
  CHECK(fromIndexText(*(*jFindings)[1].getAsObject()->getString("file")) ==
        fileE9);
  CHECK(fromIndexText(*(*jFindings)[1].getAsObject()->getString("message")) ==
        rawMsg);

  const auto *jStale = doc->getArray("staleBaseline");
  REQUIRE(jStale->size() == 1);
  CHECK(fromIndexText(*(*jStale)[0].getAsObject()->getString("file")) ==
        fileE9);
  CHECK(fromIndexText(*(*jStale)[0].getAsObject()->getString("message")) ==
        rawMsg);

  const auto *jUnused = doc->getArray("unusedSuppressions");
  REQUIRE(jUnused->size() == 1);
  CHECK(fromIndexText(*(*jUnused)[0].getAsObject()->getString("file")) ==
        fileE9);
  CHECK(fromIndexText(*(*(*jUnused)[0].getAsObject()->getArray("checks"))[0]
                           .getAsString()) == rawCheck);

  const std::string sarifText = render(renderSarif, run);
  CHECK(sarifText.find("\xef\xbf\xbd") == std::string::npos);
  auto sarif = llvm::json::parse(sarifText);
  REQUIRE(bool(sarif));
  const auto *sarifRun =
      (*sarif->getAsObject()->getArray("runs"))[0].getAsObject();
  const auto *results = sarifRun->getArray("results");
  REQUIRE(results->size() == 2);
  CHECK(fromIndexText(*(*results)[0].getAsObject()->getString("ruleId")) ==
        rawCheck);
  CHECK(fromIndexText(*(*results)[1]
                           .getAsObject()
                           ->getObject("message")
                           ->getString("text")) == rawMsg);
  auto uri = (*(*results)[1].getAsObject()->getArray("locations"))[0]
                        .getAsObject()
                        ->getObject("physicalLocation")
                        ->getObject("artifactLocation")
                        ->getString("uri");
  REQUIRE(bool(uri));
  CHECK(*uri == "src/a%E9.cpp");
}

TEST_CASE("Block-comment vycor-disable markers do not treat closing */ as '*'",
          "[CheckReport]") {
  std::string code =
      "/* vycor-disable-next-line adl-visibility */\n"          // 1
      "void f() { scale(v, 1.0); }\n"                           // 2
      "void g() { scale(v, 2.0); } "                            // 3
      "/* vycor-disable-line adl-visibility*/\n"
      "/* vycor-disable-next-line * */\n"                       // 4
      "void h() { scale(v, 3.0); }\n"                           // 5
      "/* vycor-disable-line */\n";                             // 6
  auto parsed = parseSuppressions(code, kRoot + "/block.cpp", "block.cpp");
  REQUIRE(parsed.size() == 3);
  CHECK(parsed[0].line == 1);
  CHECK(parsed[0].ownLine);
  CHECK(parsed[0].checks == std::vector<std::string>{"adl-visibility"});
  CHECK(parsed[1].line == 3);
  CHECK_FALSE(parsed[1].ownLine);
  CHECK(parsed[1].checks == std::vector<std::string>{"adl-visibility"});
  CHECK(parsed[2].line == 4);
  CHECK(parsed[2].ownLine);
  CHECK(parsed[2].checks == std::vector<std::string>{"*"});

  Diagnostic adl2 = adlAt(kRoot + "/block.cpp:2:12");
  Diagnostic esc2;
  esc2.kind = Diagnostic::Exception_Escape;
  esc2.callLocation = kRoot + "/block.cpp:2:6";
  esc2.entities = {"f"};
  esc2.message = "Exception escape in f";

  Diagnostic adl3 = adlAt(kRoot + "/block.cpp:3:12");
  Diagnostic esc5;
  esc5.kind = Diagnostic::Exception_Escape;
  esc5.callLocation = kRoot + "/block.cpp:5:6";
  esc5.entities = {"h"};
  esc5.message = "Exception escape in h";

  auto findings = buildFindings({adl2, esc2, adl3, esc5}, kRoot);
  std::vector<Suppression> unused;
  CHECK(applyInlineSuppressions(findings, {}, kRoot, unused,
                                readerFor({{kRoot + "/block.cpp", code}})) ==
        3);
  REQUIRE(findings.size() == 1);
  CHECK(findings[0].line == 2);
  CHECK(findings[0].check == "exception-escape");
  CHECK(unused.empty());
}

TEST_CASE("parseBaseline rejects non-integer and overflowing entry counts",
          "[CheckReport]") {
  std::vector<BaselineEntry> bad;
  std::string error;

  // Non-integer count values must be rejected rather than silently defaulted to 1.
  CHECK_FALSE(parseBaseline(
      "{\"version\": 2, \"findings\": [{\"fingerprint\": \"x\", \"count\": \"2\"}]}",
      bad, error));
  CHECK_FALSE(parseBaseline(
      "{\"version\": 2, \"findings\": [{\"fingerprint\": \"x\", \"count\": 1.5}]}",
      bad, error));
  CHECK_FALSE(parseBaseline(
      "{\"version\": 2, \"findings\": [{\"fingerprint\": \"x\", \"count\": null}]}",
      bad, error));
  CHECK_FALSE(parseBaseline(
      "{\"version\": 2, \"findings\": [{\"fingerprint\": \"x\", \"count\": true}]}",
      bad, error));
  CHECK_FALSE(parseBaseline(
      "{\"version\": 2, \"findings\": [{\"fingerprint\": \"x\", \"count\": []}]}",
      bad, error));

  // Counts >= 2^32 or merged counts exceeding unsigned max must be rejected
  // rather than truncating or wrapping modulo 2^32.
  CHECK_FALSE(parseBaseline(
      "{\"version\": 2, \"findings\": "
      "[{\"fingerprint\": \"x\", \"count\": 4294967296}]}",
      bad, error));
  CHECK_FALSE(parseBaseline(
      "{\"version\": 2, \"findings\": ["
      "{\"fingerprint\": \"x\", \"count\": 3000000000},"
      "{\"fingerprint\": \"x\", \"count\": 2000000000}]}",
      bad, error));
}

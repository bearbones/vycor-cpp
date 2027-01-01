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

#include "vycor/check/Report.h"

#include "vycor/check/CheckSet.h"
#include "vycor/callgraph/AtomicFile.h"
#include "vycor/callgraph/Utf8.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Regex.h"
#include "llvm/Support/xxhash.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

namespace vycor {

namespace {

constexpr const char *kHelpBase =
    "https://github.com/bearbones/vycor-cpp/blob/main/docs/checks/";
constexpr const char *kFingerprintKey = "vycorFingerprint/v1";
constexpr int64_t kBaselineVersion = 2;

bool isBuiltinCheck(const std::string &check) {
  for (const auto &info : builtinChecks())
    if (info.name == check)
      return true;
  return false;
}

std::string builtinSummary(const std::string &check) {
  for (const auto &info : builtinChecks())
    if (info.name == check)
      return info.summary;
  return "";
}

// "path:line:col" or "path:line" (index-only checks), split from the
// right so a path may itself hold ':'. Missing parts stay 0.
void splitLocation(const std::string &loc, std::string &path, unsigned &line,
                   unsigned &column) {
  path = loc;
  line = column = 0;
  llvm::StringRef rest(loc);
  unsigned nums[2] = {0, 0};
  int found = 0;
  while (found < 2) {
    size_t colon = rest.rfind(':');
    if (colon == llvm::StringRef::npos)
      break;
    unsigned value = 0;
    if (rest.substr(colon + 1).getAsInteger(10, value))
      break;
    nums[found++] = value;
    rest = rest.substr(0, colon);
  }
  if (found == 0)
    return;
  path = rest.str();
  if (found == 2) {
    line = nums[1];
    column = nums[0];
  } else {
    line = nums[0];
  }
}

// Message text with every ":<line>[:<col>]" removed and every path under
// the project root made root-relative: the identity of a finding whose
// check filled no entity field (an organization check, typically), so it
// survives unrelated edits and a moved checkout.
std::string messageIdentity(const std::string &message,
                            llvm::StringRef projectRoot) {
  static const llvm::Regex lineRef(":[0-9]+(:[0-9]+)?");
  std::string out = stripProjectRoot(message, projectRoot);
  std::string previous;
  while (out != previous) {
    previous = out;
    out = lineRef.sub("", out);
  }
  return out;
}

// RFC 3986 path encoding: unreserved characters and '/' stay.
std::string uriEncodePath(llvm::StringRef path) {
  std::string out;
  for (unsigned char c : path) {
    if (llvm::isAlnum(c) || c == '-' || c == '.' || c == '_' || c == '~' ||
        c == '/')
      out.push_back(static_cast<char>(c));
    else
      out += "%" + llvm::utohexstr(c, /*LowerCase=*/false, /*Width=*/2);
  }
  return out;
}

std::string fileUri(llvm::StringRef absPath) {
  std::string p = absPath.str();
  std::replace(p.begin(), p.end(), '\\', '/');
  if (p.empty() || p.front() != '/')
    p = "/" + p;
  return "file://" + uriEncodePath(p);
}

// Location order, except that findings a check ranked (rank != 0) follow
// the unranked ones in the order the check gave them.
bool lessFinding(const Finding &a, const Finding &b) {
  return std::tie(a.rank, a.file, a.line, a.column, a.check, a.kind,
                  a.message) < std::tie(b.rank, b.file, b.line, b.column,
                                        b.check, b.kind, b.message);
}

} // namespace

// ---------------------------------------------------------------------------
// Names and severities
// ---------------------------------------------------------------------------

const char *severityName(Severity severity) {
  switch (severity) {
  case Severity::Note:
    return "note";
  case Severity::Warning:
    return "warning";
  case Severity::Error:
    return "error";
  }
  return "warning";
}

bool parseFailOn(llvm::StringRef text, std::optional<Severity> &out) {
  if (text == "none") {
    out.reset();
    return true;
  }
  if (text == "note" || text == "any") {
    out = Severity::Note;
    return true;
  }
  if (text == "warning") {
    out = Severity::Warning;
    return true;
  }
  if (text == "error") {
    out = Severity::Error;
    return true;
  }
  return false;
}

const char *diagnosticKindName(Diagnostic::Kind kind) {
  switch (kind) {
  case Diagnostic::ADL_Fallback:
    return "ADL_Fallback";
  case Diagnostic::ADL_Ambiguity:
    return "ADL_Ambiguity";
  case Diagnostic::ADL_SameScore:
    return "ADL_SameScore";
  case Diagnostic::CTAD_Fallback:
    return "CTAD_Fallback";
  case Diagnostic::Coverage_GVAMismatch:
    return "Coverage_GVAMismatch";
  case Diagnostic::Coverage_DiscardableODR:
    return "Coverage_DiscardableODR";
  case Diagnostic::Coverage_AvailableExternally:
    return "Coverage_AvailableExternally";
  case Diagnostic::Coverage_PropertyDivergence:
    return "Coverage_PropertyDivergence";
  case Diagnostic::DeadCode_Pessimistic:
    return "DeadCode_Pessimistic";
  case Diagnostic::DeadCode_Optimistic:
    return "DeadCode_Optimistic";
  case Diagnostic::ODR_DuplicateDefinition:
    return "ODR_DuplicateDefinition";
  case Diagnostic::ODR_DivergentDefinition:
    return "ODR_DivergentDefinition";
  case Diagnostic::Specialization_Invisible:
    return "Specialization_Invisible";
  case Diagnostic::DefaultArg_Divergent:
    return "DefaultArg_Divergent";
  case Diagnostic::StaticInit_OrderDependency:
    return "StaticInit_OrderDependency";
  case Diagnostic::StaticInit_Hazard:
    return "StaticInit_Hazard";
  case Diagnostic::Exception_Escape:
    return "Exception_Escape";
  case Diagnostic::HeaderStatic_Duplicated:
    return "HeaderStatic_Duplicated";
  case Diagnostic::ExceptionSpec_Divergent:
    return "ExceptionSpec_Divergent";
  case Diagnostic::AbiLayout_Divergent:
    return "AbiLayout_Divergent";
  case Diagnostic::Internal_Unreferenced:
    return "Internal_Unreferenced";
  case Diagnostic::Internal_DeclaredInHeader:
    return "Internal_DeclaredInHeader";
  case Diagnostic::Internal_TestOnly:
    return "Internal_TestOnly";
  case Diagnostic::Internal_Unproven:
    return "Internal_Unproven";
  case Diagnostic::Noexcept_Candidate:
    return "Noexcept_Candidate";
  case Diagnostic::Noexcept_CandidateMove:
    return "Noexcept_CandidateMove";
  case Diagnostic::Noexcept_CandidateVirtual:
    return "Noexcept_CandidateVirtual";
  case Diagnostic::IsaLeak_Divergent:
    return "IsaLeak_Divergent";
  case Diagnostic::IsaLeak_Inlined:
    return "IsaLeak_Inlined";
  case Diagnostic::Custom:
    return "Custom";
  case Diagnostic::SharedGlobal_Race:
    return "SharedGlobal_Race";
  case Diagnostic::SharedGlobal_Unproven:
    return "SharedGlobal_Unproven";
  case Diagnostic::SharedGlobal_Plausible:
    return "SharedGlobal_Plausible";
  case Diagnostic::SharedGlobal_InitThenPublish:
    return "SharedGlobal_InitThenPublish";
  case Diagnostic::LockOrder_Inversion:
    return "LockOrder_Inversion";
  case Diagnostic::LockOrder_Unproven:
    return "LockOrder_Unproven";
  case Diagnostic::LockOrder_Plausible:
    return "LockOrder_Plausible";
  case Diagnostic::LockOrder_Shared:
    return "LockOrder_Shared";
  }
  return "Unknown";
}

std::string checkNameOf(const Diagnostic &diag) {
  switch (diag.kind) {
  case Diagnostic::ADL_Fallback:
  case Diagnostic::ADL_Ambiguity:
  case Diagnostic::ADL_SameScore:
    return "adl-visibility";
  case Diagnostic::CTAD_Fallback:
  case Diagnostic::Specialization_Invisible:
    return diag.kind == Diagnostic::CTAD_Fallback
               ? "ctad-visibility"
               : "specialization-visibility";
  case Diagnostic::Coverage_GVAMismatch:
  case Diagnostic::Coverage_DiscardableODR:
  case Diagnostic::Coverage_AvailableExternally:
  case Diagnostic::Coverage_PropertyDivergence:
    return "coverage-properties";
  case Diagnostic::DeadCode_Pessimistic:
  case Diagnostic::DeadCode_Optimistic:
    return "dead-code";
  case Diagnostic::ODR_DuplicateDefinition:
  case Diagnostic::ODR_DivergentDefinition:
    return "odr-violations";
  case Diagnostic::DefaultArg_Divergent:
    return "default-arg-divergence";
  case Diagnostic::StaticInit_OrderDependency:
    return "static-init-order";
  case Diagnostic::StaticInit_Hazard:
    return "static-init-hazards";
  case Diagnostic::Exception_Escape:
    return "exception-escape";
  case Diagnostic::HeaderStatic_Duplicated:
    return "header-static-duplication";
  case Diagnostic::ExceptionSpec_Divergent:
    return "exception-spec-divergence";
  case Diagnostic::AbiLayout_Divergent:
    return "abi-layout-divergence";
  case Diagnostic::Internal_Unreferenced:
  case Diagnostic::Internal_DeclaredInHeader:
  case Diagnostic::Internal_TestOnly:
  case Diagnostic::Internal_Unproven:
    return "could-be-internal";
  case Diagnostic::Noexcept_Candidate:
    return "noexcept-candidate";
  case Diagnostic::Noexcept_CandidateMove:
    return "noexcept-candidate-move";
  case Diagnostic::Noexcept_CandidateVirtual:
    return "noexcept-candidate-virtual";
  case Diagnostic::IsaLeak_Divergent:
  case Diagnostic::IsaLeak_Inlined:
    return "isa-leak";
  case Diagnostic::Custom:
    return diag.checkName.empty() ? "custom" : diag.checkName;
  case Diagnostic::SharedGlobal_Race:
  case Diagnostic::SharedGlobal_Unproven:
  case Diagnostic::SharedGlobal_Plausible:
  case Diagnostic::SharedGlobal_InitThenPublish:
    return "unsynchronized-shared-global";
  case Diagnostic::LockOrder_Inversion:
  case Diagnostic::LockOrder_Unproven:
  case Diagnostic::LockOrder_Plausible:
  case Diagnostic::LockOrder_Shared:
    return "lock-order-inversion";
  }
  return "custom";
}

Severity checkSeverity(const std::string &check) {
  // Ill-formed programs (IFNDR, ODR) are errors; heuristic or
  // whole-program-approximation checks whose findings are leads are notes.
  static const std::map<std::string, Severity> table = {
      {"adl-visibility", Severity::Warning},
      {"ctad-visibility", Severity::Warning},
      {"specialization-visibility", Severity::Error},
      {"default-arg-divergence", Severity::Warning},
      {"static-init-order", Severity::Warning},
      {"static-init-hazards", Severity::Warning},
      {"header-static-duplication", Severity::Warning},
      {"exception-spec-divergence", Severity::Error},
      {"exception-escape", Severity::Note},
      {"odr-violations", Severity::Error},
      {"abi-layout-divergence", Severity::Error},
      {"coverage-properties", Severity::Note},
      {"dead-code", Severity::Note},
      {"callback-under-lock", Severity::Warning},
      {"could-be-internal", Severity::Warning},
      {"noexcept-candidate", Severity::Note},
      {"noexcept-candidate-move", Severity::Note},
      {"noexcept-candidate-virtual", Severity::Note},
      {"exception-boundary-escape", Severity::Warning},
      {"hot-path-effects", Severity::Warning},
      {"isa-leak", Severity::Warning},
      {"unsynchronized-shared-global", Severity::Warning},
      {"lock-order-inversion", Severity::Warning},
      {"inferred-format-string", Severity::Warning},
      {"void-context-type-mismatch", Severity::Warning},
      {"error-pointer-mismatch", Severity::Warning},
      {"allocator-mismatch", Severity::Warning},
      {"uninitialized-callback-field", Severity::Warning},
  };
  auto it = table.find(check);
  return it == table.end() ? Severity::Warning : it->second;
}

Severity diagnosticSeverity(const Diagnostic &diag) {
  if (diag.note || diag.kind == Diagnostic::ADL_SameScore ||
      diag.kind == Diagnostic::DeadCode_Optimistic ||
      diag.kind == Diagnostic::Internal_DeclaredInHeader ||
      diag.kind == Diagnostic::Internal_TestOnly ||
      diag.kind == Diagnostic::Internal_Unproven ||
      diag.kind == Diagnostic::IsaLeak_Inlined ||
      diag.kind == Diagnostic::SharedGlobal_Unproven ||
      diag.kind == Diagnostic::SharedGlobal_Plausible ||
      diag.kind == Diagnostic::SharedGlobal_InitThenPublish ||
      diag.kind == Diagnostic::LockOrder_Unproven ||
      diag.kind == Diagnostic::LockOrder_Plausible ||
      diag.kind == Diagnostic::LockOrder_Shared)
    return Severity::Note;
  return checkSeverity(checkNameOf(diag));
}

std::string checkHelpUri(const std::string &check) {
  return isBuiltinCheck(check) ? std::string(kHelpBase) + check + ".md" : "";
}

// ---------------------------------------------------------------------------
// Paths and fingerprints
// ---------------------------------------------------------------------------

std::string absolutePath(llvm::StringRef path, llvm::StringRef base) {
  if (path.empty())
    return "";
  llvm::SmallString<256> abs(path);
  if (!llvm::sys::path::is_absolute(abs)) {
    llvm::SmallString<256> joined(base);
    llvm::sys::path::append(joined, path);
    abs = joined;
  }
  llvm::sys::path::remove_dots(abs, /*remove_dot_dot=*/true);
  return std::string(abs);
}

std::string relativeToRoot(llvm::StringRef path, llvm::StringRef root) {
  if (root.empty() || path.empty())
    return path.str();
  auto tryRelative = [](llvm::StringRef p,
                        llvm::StringRef r) -> std::optional<std::string> {
    while (r.size() > 1 && r.ends_with("/"))
      r = r.drop_back();
    if (p == r)
      return std::string(".");
    if (r == "/")
      return p.drop_front().str();
    if (p.starts_with(r) && p.size() > r.size() && p[r.size()] == '/')
      return p.substr(r.size() + 1).str();
    return std::nullopt;
  };
  if (auto rel = tryRelative(path, root))
    return *rel;
  llvm::SmallString<256> realRoot;
  if (!llvm::sys::fs::real_path(root, realRoot) &&
      llvm::StringRef(realRoot) != root) {
    if (auto rel = tryRelative(path, realRoot))
      return *rel;
  }
  llvm::SmallString<256> realPath;
  if (!llvm::sys::fs::real_path(path, realPath) &&
      llvm::StringRef(realPath) != path) {
    if (auto rel = tryRelative(realPath, root))
      return *rel;
    if (!realRoot.empty()) {
      if (auto rel = tryRelative(realPath, realRoot))
        return *rel;
    }
  }
  return path.str();
}

std::string stripProjectRoot(llvm::StringRef text,
                             llvm::StringRef projectRoot) {
  if (projectRoot.empty() || text.empty())
    return text.str();
  std::string out = text.str();
  auto stripOne = [&](llvm::StringRef r) {
    while (r.size() > 1 && r.ends_with("/"))
      r = r.drop_back();
    if (r.size() <= 1)
      return;
    const std::string prefix = r.str() + "/";
    std::string relative;
    size_t from = 0;
    for (size_t at; (at = out.find(prefix, from)) != std::string::npos;
         from = at + prefix.size())
      relative.append(out, from, at - from);
    relative.append(out, from, std::string::npos);
    out = std::move(relative);
  };
  stripOne(projectRoot);
  llvm::SmallString<256> realRoot;
  if (!llvm::sys::fs::real_path(projectRoot, realRoot) &&
      llvm::StringRef(realRoot) != projectRoot) {
    stripOne(realRoot);
  }
  return out;
}

namespace {

std::string commonDirAncestor(const std::string &a, const std::string &b) {
  if (a.empty())
    return b;
  if (b.empty())
    return a;
  auto itA = llvm::sys::path::begin(a), endA = llvm::sys::path::end(a);
  auto itB = llvm::sys::path::begin(b), endB = llvm::sys::path::end(b);
  llvm::SmallString<256> common;
  for (; itA != endA && itB != endB && *itA == *itB; ++itA, ++itB)
    llvm::sys::path::append(common, *itA);
  if (common.empty())
    return "/";
  return std::string(common);
}

bool isDirOrParent(llvm::StringRef ancestor, llvm::StringRef child) {
  llvm::StringRef a = ancestor;
  while (a.size() > 1 && a.ends_with("/"))
    a = a.drop_back();
  if (child == a)
    return true;
  if (a == "/")
    return child.starts_with("/");
  return child.starts_with(a) && child.size() > a.size() &&
         child[a.size()] == '/';
}

} // namespace

std::string inferProjectRoot(llvm::StringRef explicitRoot,
                             llvm::StringRef buildPath,
                             llvm::ArrayRef<std::string> sourceFiles,
                             llvm::StringRef cwd) {
  std::string absCwd = absolutePath(cwd.empty() ? "." : cwd, "/");
  if (!explicitRoot.empty())
    return absolutePath(explicitRoot, absCwd);

  std::string srcCommon;
  for (const auto &src : sourceFiles) {
    if (src.empty())
      continue;
    std::string absSrc = absolutePath(src, absCwd);
    llvm::StringRef dir = llvm::sys::path::parent_path(absSrc);
    if (!dir.empty())
      srcCommon = commonDirAncestor(srcCommon, dir.str());
  }

  std::string buildDir;
  if (!buildPath.empty()) {
    std::string absBuild = absolutePath(buildPath, absCwd);
    if (llvm::sys::fs::exists(absBuild) &&
        !llvm::sys::fs::is_directory(absBuild))
      buildDir = std::string(llvm::sys::path::parent_path(absBuild));
    else
      buildDir = absBuild;
  }

  // Walk upward from `startDir` looking for `.git`. If `startDir` started
  // inside `absCwd`, do not walk above `absCwd` so scratch directories created
  // inside a parent git checkout keep `absCwd` as their root.
  auto findGitRoot = [&](llvm::StringRef startDir) -> std::string {
    if (startDir.empty())
      return "";
    const bool startedInCwd = isDirOrParent(absCwd, startDir);
    std::string cur = startDir.str();
    while (!cur.empty()) {
      llvm::SmallString<256> dotGit(cur);
      llvm::sys::path::append(dotGit, ".git");
      if (llvm::sys::fs::exists(dotGit))
        return cur;
      if (startedInCwd && cur == absCwd)
        break;
      llvm::StringRef parent = llvm::sys::path::parent_path(cur);
      if (parent.empty() || parent == cur)
        break;
      cur.resize(parent.size());
    }
    return "";
  };

  if (!srcCommon.empty()) {
    if (std::string gitRoot = findGitRoot(srcCommon); !gitRoot.empty())
      return gitRoot;
    if (isDirOrParent(absCwd, srcCommon))
      return absCwd;
    if (!buildDir.empty()) {
      // Only fold an in-repo `<repo>/build` sibling when `srcCommon` was
      // narrowed to a single subdirectory like `<repo>/src` (never fold an
      // out-of-tree scratch build directory).
      llvm::StringRef buildParent = llvm::sys::path::parent_path(buildDir);
      if (!buildParent.empty() && buildParent != "/" &&
          llvm::sys::path::filename(buildDir) == "build" &&
          buildParent == llvm::sys::path::parent_path(srcCommon)) {
        return std::string(buildParent);
      }
    }
    return srcCommon;
  }

  std::string common = !buildDir.empty() ? buildDir : absCwd;
  if (std::string gitRoot = findGitRoot(common); !gitRoot.empty())
    return gitRoot;
  if (isDirOrParent(absCwd, common))
    return absCwd;
  return common;
}

std::string findingFingerprint(const std::string &check,
                               const std::string &kind,
                               const std::string &file,
                               const std::vector<std::string> &identity) {
  std::string key = "vycor-finding/v1";
  key.push_back('\0');
  key += check;
  key.push_back('\0');
  key += kind;
  key.push_back('\0');
  key += file;
  for (const auto &part : identity) {
    key.push_back('\0');
    key += part;
  }
  return llvm::utohexstr(llvm::xxh3_64bits(llvm::StringRef(key)),
                         /*LowerCase=*/true, /*Width=*/16);
}

std::vector<std::string> findingIdentity(const Diagnostic &diag,
                                         llvm::StringRef projectRoot) {
  std::vector<std::string> identity;
  if (!diag.entities.empty())
    identity = diag.entities;
  else if (!diag.resolvedDecl.empty() || !diag.betterDecl.empty() ||
           !diag.missingHeader.empty())
    identity = {diag.resolvedDecl, diag.betterDecl,
                diag.missingHeader.empty()
                    ? std::string()
                    : relativeToRoot(
                          absolutePath(diag.missingHeader, projectRoot),
                          projectRoot)};
  else
    identity = {messageIdentity(diag.message, projectRoot)};
  if (!diag.scope.empty())
    identity.push_back("scope=" + diag.scope);
  return identity;
}

std::vector<Finding> buildFindings(const std::vector<Diagnostic> &diags,
                                   const std::string &projectRoot,
                                   bool absolutePaths) {
  std::vector<Finding> findings;
  findings.reserve(diags.size());
  for (const auto &diag : diags) {
    Finding f;
    f.check = checkNameOf(diag);
    f.kind = diagnosticKindName(diag.kind);
    f.severity = diagnosticSeverity(diag);
    std::string spelled;
    splitLocation(diag.callLocation, spelled, f.line, f.column);
    f.rank = diag.rank;
    if (spelled.empty())
      spelled = diag.file;
    f.path = absolutePath(spelled, projectRoot);
    std::string relFile = relativeToRoot(f.path, projectRoot);
    f.file = absolutePaths ? f.path : relFile;
    f.message = absolutePaths ? diag.message
                              : stripProjectRoot(diag.message, projectRoot);
    f.fingerprint = findingFingerprint(f.check, f.kind, relFile,
                                       findingIdentity(diag, projectRoot));
    findings.push_back(std::move(f));
  }
  std::sort(findings.begin(), findings.end(), [](const Finding &a,
                                                 const Finding &b) {
    if (lessFinding(a, b))
      return true;
    if (lessFinding(b, a))
      return false;
    return a.fingerprint < b.fingerprint;
  });
  // The same header finding reached from several TUs is one finding.
  findings.erase(std::unique(findings.begin(), findings.end(),
                             [](const Finding &a, const Finding &b) {
                               return !lessFinding(a, b) &&
                                      !lessFinding(b, a) &&
                                      a.fingerprint == b.fingerprint;
                             }),
                 findings.end());
  return findings;
}

// ---------------------------------------------------------------------------
// Inline suppressions
// ---------------------------------------------------------------------------

std::vector<Suppression> parseSuppressions(llvm::StringRef text,
                                           const std::string &path,
                                           const std::string &file) {
  static const llvm::Regex marker(
      "(//|/\\*).*vycor:[[:space:]]*ignore\\[([^]]*)\\]");
  static const llvm::Regex disableMarker(
      "(//|/\\*)[[:space:]]*vycor-disable-(next-line|line)[[:space:]]+"
      "([A-Za-z0-9_,* -]+)");
  std::vector<Suppression> out;
  unsigned lineNo = 0;
  while (!text.empty()) {
    auto [line, rest] = text.split('\n');
    text = rest;
    ++lineNo;
    if (!line.contains("vycor:") && !line.contains("vycor-disable-"))
      continue;
    llvm::SmallVector<llvm::StringRef, 4> groups;
    if (marker.match(line, &groups)) {
      Suppression s;
      s.path = path;
      s.file = file;
      s.line = lineNo;
      // Only a comment alone on its line covers the next line: a trailing
      // `code; // vycor: ignore[...]` belongs to its own line.
      size_t comment = static_cast<size_t>(groups[0].data() - line.data());
      s.ownLine = line.substr(0, comment).trim().empty();
      llvm::SmallVector<llvm::StringRef, 4> names;
      groups[2].split(names, ',', -1, /*KeepEmpty=*/false);
      for (auto name : names) {
        name = name.trim();
        if (!name.empty())
          s.checks.push_back(name.str());
      }
      if (!s.checks.empty())
        out.push_back(std::move(s));
    } else if (disableMarker.match(line, &groups)) {
      Suppression s;
      s.path = path;
      s.file = file;
      s.line = lineNo;
      s.ownLine = (groups[2] == "next-line");
      llvm::StringRef rawChecks = groups[3];
      // A check list may hold '*', so in a block comment the match also takes
      // the '*' of the closing "*/".
      if (groups[1] == "/*" && rawChecks.end() != line.end() &&
          *rawChecks.end() == '/')
        rawChecks.consume_back("*");
      rawChecks = rawChecks.trim();
      llvm::SmallVector<llvm::StringRef, 4> names;
      rawChecks.split(names, ',', -1, /*KeepEmpty=*/false);
      for (auto part : names) {
        part = part.trim();
        llvm::SmallVector<llvm::StringRef, 4> tokens;
        part.split(tokens, ' ', -1, /*KeepEmpty=*/false);
        for (auto tok : tokens) {
          tok = tok.trim();
          if (tok.starts_with("--"))
            break;
          if (!tok.empty())
            s.checks.push_back(tok.str());
        }
      }
      if (!s.checks.empty())
        out.push_back(std::move(s));
    }
  }
  return out;
}

size_t applyInlineSuppressions(std::vector<Finding> &findings,
                               const std::vector<std::string> &extraFiles,
                               const std::string &projectRoot,
                               std::vector<Suppression> &unused,
                               const FileReader &reader) {
  FileReader read = reader ? reader : [](const std::string &path,
                                         std::string &text) {
    auto buf = llvm::MemoryBuffer::getFile(path, /*IsText=*/true);
    if (!buf)
      return false;
    text = (*buf)->getBuffer().str();
    return true;
  };

  // Scan order: finding files then the extra files, each once, sorted so
  // the unused list comes out in a stable order.
  std::set<std::string> paths;
  for (const auto &f : findings)
    if (!f.path.empty())
      paths.insert(f.path);
  for (const auto &p : extraFiles)
    paths.insert(absolutePath(p, projectRoot));

  std::map<std::string, std::vector<Suppression>> byPath;
  for (const auto &path : paths) {
    std::string text;
    if (!read(path, text))
      continue;
    auto parsed =
        parseSuppressions(text, path, relativeToRoot(path, projectRoot));
    if (!parsed.empty())
      byPath[path] = std::move(parsed);
  }

  size_t removed = 0;
  std::vector<Finding> kept;
  kept.reserve(findings.size());
  for (auto &f : findings) {
    bool suppressed = false;
    auto it = byPath.find(f.path);
    if (it != byPath.end() && f.line) {
      for (auto &s : it->second) {
        if (s.line != f.line && !(s.ownLine && s.line + 1 == f.line))
          continue;
        for (const auto &name : s.checks)
          if (name == "*" || name == f.check) {
            s.used = true;
            suppressed = true;
          }
      }
    }
    if (suppressed)
      ++removed;
    else
      kept.push_back(std::move(f));
  }
  findings = std::move(kept);

  unused.clear();
  for (const auto &kv : byPath)
    for (const auto &s : kv.second)
      if (!s.used)
        unused.push_back(s);
  std::sort(unused.begin(), unused.end(),
            [](const Suppression &a, const Suppression &b) {
              return std::tie(a.file, a.line) < std::tie(b.file, b.line);
            });
  return removed;
}

// ---------------------------------------------------------------------------
// Baseline
// ---------------------------------------------------------------------------

bool writeBaselineFile(const std::string &path,
                       const std::vector<Finding> &findings,
                       std::string &error) {
  // One entry per distinct fingerprint, with how many findings carry it;
  // check, file, and message are the first such finding's.
  std::map<std::string, BaselineEntry> byFingerprint;
  for (const auto &f : findings) {
    auto [it, inserted] = byFingerprint.try_emplace(f.fingerprint);
    if (inserted) {
      it->second.fingerprint = f.fingerprint;
      it->second.check = f.check;
      it->second.file = f.file;
      it->second.message = f.message;
      it->second.count = 0;
    }
    ++it->second.count;
  }
  return writeFileAtomically(
      path,
      [&](llvm::raw_ostream &os) {
        llvm::json::OStream j(os, 2);
        j.object([&] {
          j.attribute("version", kBaselineVersion);
          j.attribute("tool", "vycor-cpp check");
          j.attributeArray("findings", [&] {
            for (const auto &kv : byFingerprint)
              j.object([&] {
                const BaselineEntry &e = kv.second;
                j.attribute("fingerprint", e.fingerprint);
                j.attribute("count", static_cast<int64_t>(e.count));
                j.attribute("check", toIndexText(e.check));
                j.attribute("file", toIndexText(e.file));
                j.attribute("message", toIndexText(e.message));
              });
          });
        });
        os << "\n";
      },
      &error);
}

bool parseBaseline(llvm::StringRef text, std::vector<BaselineEntry> &entries,
                   std::string &error) {
  auto parsed = llvm::json::parse(text);
  if (!parsed) {
    error = "not JSON: " + llvm::toString(parsed.takeError());
    return false;
  }
  const auto *root = parsed->getAsObject();
  if (!root) {
    error = "not a JSON object";
    return false;
  }
  auto version = root->getInteger("version");
  if (!version || (*version != 1 && *version != kBaselineVersion)) {
    error = "unsupported baseline version (expected 1 or " +
            std::to_string(kBaselineVersion) + ")";
    return false;
  }
  const auto *list = root->getArray("findings");
  if (!list) {
    error = "no \"findings\" array";
    return false;
  }
  // Merged by fingerprint: version 1 wrote one entry per finding, with
  // "-1", "-2", ... suffixes on colliding fingerprints, which are dropped
  // here (each such entry counts once).
  std::map<std::string, BaselineEntry> byFingerprint;
  for (const auto &item : *list) {
    const auto *obj = item.getAsObject();
    auto fp = obj ? obj->getString("fingerprint") : std::nullopt;
    if (!fp) {
      error = "a baseline entry has no \"fingerprint\"";
      return false;
    }
    llvm::StringRef bare = *fp;
    if (*version == 1)
      bare = bare.split('-').first;
    unsigned count = 1;
    if (const llvm::json::Value *cv = obj->get("count")) {
      auto c = cv->getAsInteger();
      if (!c) {
        error = "baseline entry " + bare.str() + " has a non-integer count";
        return false;
      }
      if (*c < 1) {
        error = "baseline entry " + bare.str() + " has a count below 1";
        return false;
      }
      if (*c > std::numeric_limits<unsigned>::max()) {
        error = "baseline entry " + bare.str() + " count overflows";
        return false;
      }
      count = static_cast<unsigned>(*c);
    }
    auto [it, inserted] = byFingerprint.try_emplace(bare.str());
    BaselineEntry &e = it->second;
    if (inserted) {
      e.fingerprint = bare.str();
      e.count = 0;
      if (auto v = obj->getString("check"))
        e.check = fromIndexText(*v);
      if (auto v = obj->getString("file"))
        e.file = fromIndexText(*v);
      if (auto v = obj->getString("message"))
        e.message = fromIndexText(*v);
    }
    if (e.count > std::numeric_limits<unsigned>::max() - count) {
      error = "baseline entry " + bare.str() + " count overflows";
      return false;
    }
    e.count += count;
  }
  entries.clear();
  for (auto &kv : byFingerprint)
    entries.push_back(std::move(kv.second));
  return true;
}

bool readBaselineFile(const std::string &path,
                      std::vector<BaselineEntry> &entries,
                      std::string &error) {
  auto buf = llvm::MemoryBuffer::getFile(path, /*IsText=*/true);
  if (!buf) {
    error = "cannot read " + path + ": " + buf.getError().message();
    return false;
  }
  if (!parseBaseline((*buf)->getBuffer(), entries, error)) {
    error = path + ": " + error;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Changed lines
// ---------------------------------------------------------------------------

namespace {

bool patchPathMatches(llvm::StringRef patchFile, llvm::StringRef absPath) {
  llvm::SmallString<256> p(patchFile);
  llvm::sys::path::remove_dots(p, /*remove_dot_dot=*/true);
  llvm::StringRef rel = p;
  if (rel.empty())
    return false;
  if (llvm::sys::path::is_absolute(rel))
    return rel == absPath;
  return absPath == rel ||
         (absPath.ends_with(rel) &&
          absPath[absPath.size() - rel.size() - 1] == '/');
}

bool onChangedLine(const Finding &f, const std::vector<PatchRange> &ranges) {
  if (!f.line || f.path.empty())
    return false;
  for (const auto &r : ranges)
    // A pure deletion's range already spans the two lines around it
    // (parseUnifiedDiff).
    if (patchPathMatches(r.file, f.path) && f.line >= r.firstLine &&
        f.line <= r.lastLine)
      return true;
  return false;
}

} // namespace

size_t applyBaseline(std::vector<Finding> &findings,
                     const std::vector<BaselineEntry> &baseline,
                     std::vector<BaselineEntry> &stale,
                     const std::vector<PatchRange> *changedLines) {
  std::unordered_map<std::string, const BaselineEntry *> byFingerprint;
  for (const auto &e : baseline)
    byFingerprint[e.fingerprint] = &e;

  // Per fingerprint, the findings carrying it (in report order).
  std::map<std::string, std::vector<size_t>> groups;
  for (size_t i = 0; i < findings.size(); ++i)
    groups[findings[i].fingerprint].push_back(i);

  std::vector<bool> report(findings.size(), true);
  size_t removed = 0;
  stale.clear();
  for (auto &[fingerprint, members] : groups) {
    auto it = byFingerprint.find(fingerprint);
    size_t known = it == byFingerprint.end() ? 0 : it->second->count;
    if (members.size() <= known) {
      for (size_t i : members)
        report[i] = false;
      removed += members.size();
      if (members.size() < known) {
        BaselineEntry e = *it->second;
        e.count = static_cast<unsigned>(known - members.size());
        stale.push_back(std::move(e));
      }
      continue;
    }
    // More findings than the baseline knows: the surplus is new. Which of
    // the identical findings is the new one is unknowable, so the ones on
    // changed lines are reported first (under --patch-file / --git-base
    // the new code is there), then the rest in report order.
    size_t surplus = members.size() - known;
    std::stable_partition(members.begin(), members.end(), [&](size_t i) {
      return changedLines && onChangedLine(findings[i], *changedLines);
    });
    for (size_t k = surplus; k < members.size(); ++k)
      report[members[k]] = false;
    removed += known;
  }
  for (const auto &e : baseline)
    if (!groups.count(e.fingerprint))
      stale.push_back(e);

  std::vector<Finding> kept;
  kept.reserve(findings.size() - removed);
  for (size_t i = 0; i < findings.size(); ++i)
    if (report[i])
      kept.push_back(std::move(findings[i]));
  findings = std::move(kept);
  std::sort(stale.begin(), stale.end(),
            [](const BaselineEntry &a, const BaselineEntry &b) {
              return std::tie(a.file, a.check, a.fingerprint) <
                     std::tie(b.file, b.check, b.fingerprint);
            });
  return removed;
}

size_t staleBaselineCount(const std::vector<BaselineEntry> &stale) {
  size_t n = 0;
  for (const auto &e : stale)
    n += e.count;
  return n;
}

size_t filterToChangedLines(std::vector<Finding> &findings,
                            const std::vector<PatchRange> &ranges) {
  size_t removed = 0;
  std::vector<Finding> kept;
  kept.reserve(findings.size());
  for (auto &f : findings) {
    if (onChangedLine(f, ranges))
      kept.push_back(std::move(f));
    else
      ++removed;
  }
  findings = std::move(kept);
  return removed;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

const char *checkTuStatusName(TuStatus status) {
  return status == TuStatus::Indexed ? "analyzed" : tuStatusName(status);
}

size_t failedTuCount(const CheckRun &run) {
  size_t n = 0;
  for (const auto &tu : run.tus)
    if (tu.second.status != TuStatus::Indexed)
      ++n;
  return n;
}

void renderText(const CheckRun &run, llvm::raw_ostream &os) {
  for (const auto &f : run.findings) {
    if (!f.file.empty()) {
      os << f.file;
      if (f.line) {
        os << ":" << f.line;
        if (f.column)
          os << ":" << f.column;
      }
      os << ": ";
    }
    os << "[" << f.check << "] " << f.message << "\n";
  }
  if (run.findings.empty() && failedTuCount(run) == 0)
    os << "check: no issues found.\n";
}

namespace {

void writeTus(llvm::json::OStream &j, const CheckRun &run) {
  j.attributeArray("tus", [&] {
    // Named references, not structured bindings: a lambda capturing a
    // structured binding is C++20 (clang -Wc++20-extensions).
    for (const auto &tu : run.tus) {
      const std::string &path = tu.first;
      const auto &outcome = tu.second;
      j.object([&] {
        j.attribute("file",
                    toIndexText(run.absolutePaths
                                    ? path
                                    : relativeToRoot(path, run.projectRoot)));
        j.attribute("status", checkTuStatusName(outcome.status));
        if (!outcome.detail.empty() && outcome.status != TuStatus::Indexed)
          j.attribute("detail", toIndexText(outcome.detail));
      });
    }
  });
}

} // namespace

void renderJson(const CheckRun &run, llvm::raw_ostream &os) {
  llvm::json::OStream j(os, 2);
  const size_t failed = failedTuCount(run);
  j.object([&] {
    j.attribute("version", 1);
    j.attributeObject("summary", [&] {
      j.attribute("tus", static_cast<int64_t>(run.tus.size()));
      j.attribute("analyzed", static_cast<int64_t>(run.tus.size() - failed));
      j.attribute("failed", static_cast<int64_t>(failed));
      j.attribute("findings", static_cast<int64_t>(run.findings.size()));
      j.attribute("suppressed", static_cast<int64_t>(run.suppressed));
      if (run.baselineUsed) {
        j.attribute("baselined", static_cast<int64_t>(run.baselined));
        j.attribute("staleBaseline",
                    static_cast<int64_t>(staleBaselineCount(run.staleBaseline)));
      }
      if (run.changedLinesUsed)
        j.attribute("outsideChanges",
                    static_cast<int64_t>(run.outsideChanges));
    });
    writeTus(j, run);
    j.attributeArray("findings", [&] {
      for (const auto &f : run.findings)
        j.object([&] {
          j.attribute("check", toIndexText(f.check));
          j.attribute("kind", f.kind);
          j.attribute("severity", severityName(f.severity));
          j.attribute("file", toIndexText(f.file));
          j.attribute("line", static_cast<int64_t>(f.line));
          j.attribute("column", static_cast<int64_t>(f.column));
          j.attribute("message", toIndexText(f.message));
          j.attribute("fingerprint", f.fingerprint);
          if (f.rank)
            j.attribute("rank", static_cast<int64_t>(f.rank));
        });
    });
    if (run.baselineUsed)
      j.attributeArray("staleBaseline", [&] {
        for (const auto &e : run.staleBaseline)
          j.object([&] {
            j.attribute("fingerprint", e.fingerprint);
            j.attribute("count", static_cast<int64_t>(e.count));
            j.attribute("check", toIndexText(e.check));
            j.attribute("file", toIndexText(e.file));
            j.attribute("message", toIndexText(e.message));
          });
      });
    if (run.reportUnusedSuppressions)
      j.attributeArray("unusedSuppressions", [&] {
        for (const auto &s : run.unusedSuppressions)
          j.object([&] {
            j.attribute("file", toIndexText(s.file));
            j.attribute("line", static_cast<int64_t>(s.line));
            j.attributeArray("checks", [&] {
              for (const auto &c : s.checks)
                j.value(toIndexText(c));
            });
          });
      });
  });
  os << "\n";
}

void renderSarif(const CheckRun &run, llvm::raw_ostream &os) {
  // One rule per enabled check, plus any check a finding names that the
  // enabled set does not (an organization check reporting under another
  // name): sorted by id, so ruleIndex is stable.
  std::set<std::string> ruleSet(run.checks.begin(), run.checks.end());
  for (const auto &f : run.findings)
    ruleSet.insert(f.check);
  std::vector<std::string> rules(ruleSet.begin(), ruleSet.end());
  std::unordered_map<std::string, size_t> ruleIndex;
  for (size_t i = 0; i < rules.size(); ++i)
    ruleIndex[rules[i]] = i;

  std::string rootUri = fileUri(run.projectRoot);
  if (rootUri.back() != '/')
    rootUri += "/";

  auto artifactLocation = [&](llvm::json::OStream &j,
                              const std::string &absPath) {
    std::string rel = relativeToRoot(absPath, run.projectRoot);
    j.attributeObject("artifactLocation", [&] {
      if (rel != absPath) {
        j.attribute("uri", uriEncodePath(rel));
        j.attribute("uriBaseId", "%SRCROOT%");
      } else {
        j.attribute("uri", fileUri(absPath));
      }
    });
  };

  const size_t failed = failedTuCount(run);
  llvm::json::OStream j(os, 2);
  j.object([&] {
    j.attribute("$schema", "https://json.schemastore.org/sarif-2.1.0.json");
    j.attribute("version", "2.1.0");
    j.attributeArray("runs", [&] {
      j.object([&] {
        j.attributeObject("tool", [&] {
          j.attributeObject("driver", [&] {
            j.attribute("name", "vycor-cpp check");
            if (!run.toolVersion.empty())
              j.attribute("version", run.toolVersion);
            j.attribute("informationUri",
                        "https://github.com/bearbones/vycor-cpp");
            j.attributeArray("rules", [&] {
              for (const auto &id : rules)
                j.object([&] {
                  const std::string ruleId = toIndexText(id);
                  j.attribute("id", ruleId);
                  j.attribute("name", ruleId);
                  std::string summary = builtinSummary(id);
                  j.attributeObject("shortDescription", [&] {
                    j.attribute("text", summary.empty()
                                            ? "Organization check " + ruleId
                                            : summary);
                  });
                  std::string help = checkHelpUri(id);
                  if (!help.empty())
                    j.attribute("helpUri", help);
                  j.attributeObject("defaultConfiguration", [&] {
                    j.attribute("level", severityName(checkSeverity(id)));
                  });
                });
            });
          });
        });
        j.attributeObject("originalUriBaseIds", [&] {
          j.attributeObject("%SRCROOT%",
                            [&] { j.attribute("uri", rootUri); });
        });
        j.attributeArray("invocations", [&] {
          j.object([&] {
            j.attribute("executionSuccessful", failed == 0);
            j.attributeArray("toolExecutionNotifications", [&] {
              for (const auto &tu : run.tus) {
                const std::string &path = tu.first; // captured below
                const auto &outcome = tu.second;
                if (outcome.status == TuStatus::Indexed)
                  continue;
                j.object([&] {
                  j.attribute("level", "error");
                  j.attributeObject("message", [&] {
                    std::string text =
                        "TU failed (" +
                        std::string(checkTuStatusName(outcome.status));
                    if (!outcome.detail.empty())
                      text += ": " + outcome.detail;
                    text += "): " + relativeToRoot(path, run.projectRoot);
                    j.attribute("text", toIndexText(text));
                  });
                  j.attributeArray("locations", [&] {
                    j.object([&] {
                      j.attributeObject("physicalLocation", [&] {
                        artifactLocation(j, path);
                      });
                    });
                  });
                });
              }
            });
          });
        });
        j.attributeArray("results", [&] {
          for (const auto &f : run.findings)
            j.object([&] {
              j.attribute("ruleId", toIndexText(f.check));
              j.attribute("ruleIndex",
                          static_cast<int64_t>(ruleIndex[f.check]));
              j.attribute("level", severityName(f.severity));
              j.attributeObject(
                  "message", [&] { j.attribute("text", toIndexText(f.message)); });
              if (!f.path.empty())
                j.attributeArray("locations", [&] {
                  j.object([&] {
                    j.attributeObject("physicalLocation", [&] {
                      artifactLocation(j, f.path);
                      if (f.line)
                        j.attributeObject("region", [&] {
                          j.attribute("startLine",
                                      static_cast<int64_t>(f.line));
                          if (f.column)
                            j.attribute("startColumn",
                                        static_cast<int64_t>(f.column));
                        });
                    });
                  });
                });
              j.attributeObject("partialFingerprints", [&] {
                j.attribute(kFingerprintKey, f.fingerprint);
              });
              j.attributeObject("properties", [&] {
                j.attribute("kind", f.kind);
                if (f.rank)
                  j.attribute("order", static_cast<int64_t>(f.rank));
              });
            });
        });
      });
    });
  });
  os << "\n";
}

void renderSummary(const CheckRun &run, llvm::raw_ostream &err) {
  const size_t failed = failedTuCount(run);
  err << "check: " << run.tus.size() << " TU(s): "
      << (run.tus.size() - failed) << " analyzed, " << failed << " failed\n";
  for (const auto &[path, outcome] : run.tus) {
    if (outcome.status == TuStatus::Indexed)
      continue;
    err << "check:   failed: "
        << (run.absolutePaths ? path : relativeToRoot(path, run.projectRoot))
        << " (" << checkTuStatusName(outcome.status);
    if (!outcome.detail.empty())
      err << ": " << outcome.detail;
    err << ")\n";
  }
  err << "check: " << run.findings.size() << " finding(s) reported";
  if (run.suppressed)
    err << "; " << run.suppressed << " suppressed inline";
  if (run.baselineUsed)
    err << "; " << run.baselined << " in the baseline";
  if (run.changedLinesUsed)
    err << "; " << run.outsideChanges << " outside the changed lines";
  err << "\n";
  if (run.baselineUsed && !run.staleBaseline.empty()) {
    const size_t stale = staleBaselineCount(run.staleBaseline);
    err << "check: " << stale << " baseline entr"
        << (stale == 1 ? "y" : "ies")
        << " no longer found (stale; rewrite the baseline with "
           "--write-baseline to drop):\n";
    for (const auto &e : run.staleBaseline) {
      err << "check:   " << e.fingerprint << " [" << e.check << "] "
          << e.file;
      if (e.count > 1)
        err << " (x" << e.count << ")";
      err << "\n";
    }
  }
  if (run.reportUnusedSuppressions)
    for (const auto &s : run.unusedSuppressions) {
      err << s.file << ":" << s.line << ": unused suppression ignore[";
      for (size_t i = 0; i < s.checks.size(); ++i)
        err << (i ? "," : "") << s.checks[i];
      err << "]\n";
    }
}

int checkExitCode(const CheckRun &run, std::optional<Severity> failOn,
                   bool allowParseFailures) {
  if (!allowParseFailures && failedTuCount(run) > 0)
    return kCheckExitParseFailures;
  if (failOn)
    for (const auto &f : run.findings)
      if (f.severity >= *failOn)
        return kCheckExitFindings;
  return kCheckExitClean;
}

} // namespace vycor

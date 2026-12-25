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

#include "vycor/check/Indexer.h"
#include "vycor/callgraph/UsrIdent.h"
#include "vycor/check/FactCheck.h"
#include "vycor/check/IsaLeak.h"
#include "vycor/check/NoexceptFacts.h"
#include "vycor/check/TypeNormalize.h"
#include "vycor/compat/ClangVersion.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Attr.h"
#include "clang/AST/ODRHash.h"
#include "clang/AST/RecordLayout.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Index/USRGeneration.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Lex/Lexer.h"

#include <algorithm>
#include <iterator>

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

namespace vycor {

std::string formatTemplateArgs(const clang::TemplateArgumentList &args,
                               const clang::ASTContext &context) {
  clang::PrintingPolicy policy(context.getLangOpts());
  policy.SuppressTagKeyword = true;
  std::string out;
  llvm::raw_string_ostream os(out);
  for (unsigned i = 0; i < args.size(); ++i) {
    if (i)
      os << ", ";
    clang::TemplateArgument arg = args[i];
    // Canonicalize type arguments so both sides of the join print typedefs
    // and sugar identically.
    if (arg.getKind() == clang::TemplateArgument::Type) {
      os << arg.getAsType().getCanonicalType().getAsString(policy);
      continue;
    }
    arg.print(policy, os, /*IncludeType=*/true);
  }
  os.flush();
  return out;
}

// --- IndexerVisitor ---

// Record default arguments actually WRITTEN at this declaration site.
// hasInheritedDefaultArg filters redeclarations that merely inherit a
// default from an earlier declaration in the same TU, so each entry is a
// site that spelled the default out — the unit the divergence analysis
// compares. Always collected: scanning parameters costs nothing.

IndexerVisitor::IndexerVisitor(GlobalIndex &index, clang::SourceManager &sm,
                               bool collectOdr, bool collectSummaries,
                               bool collectAbiLayouts)
    : index_(index), sm_(sm), collectOdr_(collectOdr),
      collectSummaries_(collectSummaries),
      collectAbiLayouts_(collectAbiLayouts) {}

// ODR definition-site hashing (--odr-diag). Only vague-linkage entities are
// interesting: their definitions are legal in many TUs and the linker
// merges them WITHOUT comparing content, so a mismatch is silent — exactly
// what ordinary builds can't diagnose (duplicate strong symbols already
// fail the link). Internal-linkage entities are per-TU by design and
// exempt; templates and implicit instantiations are out of scope for now;
// system headers are skipped for cost and noise.
namespace {

std::string odrQualifiedName(const clang::NamedDecl *decl,
                             const clang::SourceManager &sm) {
  const clang::FunctionDecl *outermostFn = nullptr;
  for (const clang::DeclContext *dc = decl->getDeclContext(); dc;
       dc = dc->getParent()) {
    if (const auto *fd = llvm::dyn_cast<clang::FunctionDecl>(dc))
      outermostFn = fd;
  }
  if (!outermostFn)
    return decl->getQualifiedNameAsString();

  std::vector<std::string> parts;
  parts.push_back(decl->getNameAsString());
  for (const clang::DeclContext *dc = decl->getDeclContext();
       dc && dc != outermostFn; dc = dc->getParent()) {
    if (const auto *fd = llvm::dyn_cast<clang::FunctionDecl>(dc)) {
      parts.push_back(fd->getNameAsString() + "(" +
                      fd->getType().getAsString() + ")");
    } else if (const auto *rd = llvm::dyn_cast<clang::CXXRecordDecl>(dc)) {
      if (rd->isLambda()) {
        unsigned mangling = rd->getLambdaManglingNumber();
        if (mangling > 0) {
          parts.push_back("lambda#" + std::to_string(mangling));
        } else {
          auto loc = sm.getSpellingLoc(rd->getLocation());
          parts.push_back("lambda@" +
                          std::to_string(sm.getSpellingLineNumber(loc)) + ":" +
                          std::to_string(sm.getSpellingColumnNumber(loc)));
        }
      } else {
        std::string name = rd->getNameAsString();
        if (!name.empty())
          parts.push_back(std::move(name));
      }
    } else if (const auto *nd = llvm::dyn_cast<clang::NamedDecl>(dc)) {
      std::string name = nd->getNameAsString();
      if (!name.empty())
        parts.push_back(std::move(name));
    }
  }
  std::string out = outermostFn->getQualifiedNameAsString() + "(" +
                    outermostFn->getType().getAsString() + ")";
  for (auto it = parts.rbegin(); it != parts.rend(); ++it)
    out += "::" + *it;
  return out;
}

} // namespace

void IndexerVisitor::maybeRecordOdrFunction(clang::FunctionDecl *decl) {
  if (!collectOdr_)
    return;
  if (!decl->isThisDeclarationADefinition() || !decl->hasBody())
    return;
  if (!decl->isInlined()) // non-inline: one definition, linker enforces
    return;
  if (!decl->isExternallyVisible())
    return;
  if (decl->isDependentContext() || decl->getDescribedFunctionTemplate())
    return;
  if (decl->getTemplateSpecializationKind() ==
      clang::TSK_ImplicitInstantiation)
    return;
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(loc))
    return;

  clang::ODRHash hash;
  hash.AddFunctionDecl(decl);

  OdrEntry entry;
  entry.qualifiedName = odrQualifiedName(decl, sm_);
  // Full function type spelling: distinguishes overloads and const/ref
  // qualified method pairs in one string.
  entry.signature = decl->getType().getAsString();
  entry.isClass = false;
  if (const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(decl))
    entry.enclosingClass = odrQualifiedName(method->getParent(), sm_);
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(decl->getLocation());
  entry.odrHash = hash.CalculateHash();
  if (auto mainFile = sm_.getFileEntryRefForID(sm_.getMainFileID()))
    entry.tuPath = absoluteFileName(sm_, mainFile->getName());
  index_.addOdrEntry(entry);
}

void IndexerVisitor::maybeRecordOdrClass(clang::CXXRecordDecl *decl) {
  if (!collectOdr_)
    return;
  if (!decl->isCompleteDefinition() || decl->isLambda() ||
      !decl->getIdentifier())
    return;
  if (!decl->isExternallyVisible())
    return;
  if (decl->isDependentType() || decl->getDescribedClassTemplate())
    return;
  if (const auto *spec =
          llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(decl))
    if (spec->getSpecializationKind() == clang::TSK_ImplicitInstantiation)
      return;
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(loc))
    return;

  clang::ODRHash hash;
  hash.AddCXXRecordDecl(decl);

  OdrEntry entry;
  entry.qualifiedName = odrQualifiedName(decl, sm_);
  entry.isClass = true;
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(decl->getLocation());
  entry.odrHash = hash.CalculateHash();
  if (auto mainFile = sm_.getFileEntryRefForID(sm_.getMainFileID()))
    entry.tuPath = absoluteFileName(sm_, mainFile->getName());
  index_.addOdrEntry(entry);
}

void IndexerVisitor::maybeRecordAbiLayout(clang::CXXRecordDecl *decl) {
  if (!collectAbiLayouts_ || !astContext_ || !decl->isCompleteDefinition() ||
      decl->isInvalidDecl() || decl->isLambda() || !decl->getIdentifier() ||
      !decl->isExternallyVisible() || decl->isDependentType() ||
      decl->getDescribedClassTemplate())
    return;
  // Inline-function local types can be externally visible in Clang's linkage
  // model, but they are not a shared ABI record. Do not group them by name.
  for (auto *dc = decl->getDeclContext(); dc; dc = dc->getParent())
    if (dc->isFunctionOrMethod())
      return;
  if (const auto *spec =
          llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(decl))
    if (spec->getSpecializationKind() == clang::TSK_ImplicitInstantiation)
      return;
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(loc))
    return;
  llvm::SmallString<128> usr;
  if (clang::index::generateUSRForDecl(decl, usr))
    return;
  const auto &target = astContext_->getTargetInfo();
  const auto &layout = astContext_->getASTRecordLayout(decl);
  AbiLayoutEntry entry;
  entry.usr = std::string(usr);
  entry.qualifiedName = decl->getQualifiedNameAsString();
  entry.targetAbi = target.getTriple().str() + "|" +
                    target.getDataLayoutString() +
                    "|cxx=" + std::to_string(target.getCXXABI().getKind());
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(loc);
  if (auto mainFile = sm_.getFileEntryRefForID(sm_.getMainFileID()))
    entry.tuPath = absoluteFileName(sm_, mainFile->getName());
  auto fact = [&](const std::string &key, int64_t value) {
    entry.layout += key + "=" + std::to_string(value) + ";";
  };
  auto bits = [&](clang::CharUnits n) {
    return n.getQuantity() * astContext_->getCharWidth();
  };
  fact("size(bits)", bits(layout.getSize()));
  fact("alignment(bits)", bits(layout.getAlignment()));
  fact("data-size(bits)", bits(layout.getDataSize()));
  fact("nonvirtual-size(bits)", bits(layout.getNonVirtualSize()));
  fact("nonvirtual-alignment(bits)", bits(layout.getNonVirtualAlignment()));
  fact("field-count", std::distance(decl->field_begin(), decl->field_end()));
  unsigned i = 0;
  for (const auto *field : decl->fields()) {
    const auto prefix = "field[" + std::to_string(i) + "]";
    fact(prefix + ".offset(bits)", layout.getFieldOffset(i++));
    if (!field->getType()->isIncompleteType())
      fact(prefix + ".size(bits)", astContext_->getTypeSize(field->getType()));
    else if (field->getType()->isIncompleteArrayType())
      fact(prefix + ".size(bits)", 0); // flexible tail contributes no storage
    else
      return; // no complete layout witness for an unknown field size
    if (field->isBitField())
      fact(prefix + ".bit-width", field->getBitWidth()
                                      ->EvaluateKnownConstInt(*astContext_)
                                      .getZExtValue());
  }
  fact("base-count", decl->getNumBases());
  i = 0;
  for (const auto &base : decl->bases()) {
    if (!base.isVirtual())
      fact("base[" + std::to_string(i) + "].offset(bits)",
           bits(layout.getBaseClassOffset(
               base.getType()->getAsCXXRecordDecl())));
    ++i;
  }
  fact("virtual-base-count", decl->getNumVBases());
  i = 0;
  for (const auto &base : decl->vbases())
    fact(
        "vbase[" + std::to_string(i++) + "].offset(bits)",
        bits(layout.getVBaseClassOffset(base.getType()->getAsCXXRecordDecl())));
  fact("own-vfptr", layout.hasOwnVFPtr());
  fact("own-vbptr", layout.hasOwnVBPtr());
  if (layout.hasOwnVBPtr())
    fact("vbptr-offset(bits)", bits(layout.getVBPtrOffset()));
  index_.addAbiLayout(entry);
}

void IndexerVisitor::maybeRecordDefaultArgs(clang::FunctionDecl *decl) {
  if (!astContext_)
    return;
  if (!decl->isExternallyVisible())
    return;
  if (decl->isDependentContext() || decl->getDescribedFunctionTemplate())
    return;
  if (decl->getTemplateSpecializationKind() ==
      clang::TSK_ImplicitInstantiation)
    return;
  auto declLoc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(declLoc))
    return;

  for (unsigned i = 0; i < decl->getNumParams(); ++i) {
    const clang::ParmVarDecl *param = decl->getParamDecl(i);
    if (!param->hasDefaultArg() || param->hasInheritedDefaultArg() ||
        param->hasUninstantiatedDefaultArg())
      continue;
    auto range = clang::CharSourceRange::getTokenRange(
        param->getDefaultArgRange());
    llvm::StringRef text = clang::Lexer::getSourceText(
        range, sm_, astContext_->getLangOpts());
    if (text.empty())
      continue; // macro-mangled or invalid range: nothing comparable

    DefaultArgEntry entry;
    entry.qualifiedName = decl->getQualifiedNameAsString();
    entry.signature = decl->getType().getAsString();
    entry.paramIndex = i;
    entry.paramName = param->getNameAsString();
    entry.defaultText = text.trim().str();
    entry.filePath = getFilePath(decl->getLocation());
    entry.line = sm_.getSpellingLineNumber(decl->getLocation());
    index_.addDefaultArg(entry);
  }
}

namespace {

// Collects what a body (or initializer expression) touches: directly
// referenced static-storage globals, directly called
// functions/constructors (split into all vs. not-inside-a-try), and
// whether a throw occurs outside every try. Serves the static-init
// checks' seeds and the exception-escape summaries in one walk.
class BodyCollector : public clang::RecursiveASTVisitor<BodyCollector> {
public:
  explicit BodyCollector(const clang::SourceManager *sm = nullptr,
                         UsrCache *usrs = nullptr)
      : sm_(sm), usrs_(usrs) {}

  std::vector<std::string> referencedGlobals;
  std::vector<std::string> calledFunctions;
  // With a UsrCache: each call's (call-graph USR, qualified name).
  std::vector<std::pair<std::string, std::string>> calledUsrs;
  std::vector<std::string> unguardedCalls;
  std::vector<std::pair<std::string, std::string>> unguardedCallSites;
  std::string uncaughtThrowSite;
  bool hasUncaughtThrow = false;

  bool VisitDeclRefExpr(clang::DeclRefExpr *ref) {
    const auto *var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl());
    if (!var || !var->hasGlobalStorage() || var->isStaticLocal())
      return true;
    if (!var->isExternallyVisible())
      return true; // internal linkage: same-TU by definition, ordered
    add(referencedGlobals, var->getQualifiedNameAsString());
    return true;
  }

  bool VisitCallExpr(clang::CallExpr *call) {
    if (const auto *callee = call->getDirectCallee()) {
      recordCall(callee->getQualifiedNameAsString(), call->getBeginLoc());
      recordUsr(callee);
    }
    return true;
  }

  bool VisitCXXConstructExpr(clang::CXXConstructExpr *construct) {
    if (const auto *ctor = construct->getConstructor()) {
      recordCall(ctor->getQualifiedNameAsString(), construct->getBeginLoc());
      recordUsr(ctor);
    }
    return true;
  }

  bool VisitCXXThrowExpr(clang::CXXThrowExpr *expr) {
    // A throw lexically inside a try is conservatively treated as locally
    // handled (matching handler types is out of scope) — precision over
    // recall.
    if (tryDepth_ == 0) {
      hasUncaughtThrow = true;
      if (uncaughtThrowSite.empty() && expr)
        uncaughtThrowSite = formatSite(expr->getBeginLoc());
    }
    return true;
  }

  // Traverse the try block at increased guard depth; handlers at the
  // outer depth (a rethrow from a handler escapes unless an OUTER try
  // catches it).
  bool TraverseCXXTryStmt(clang::CXXTryStmt *stmt) {
    ++tryDepth_;
    TraverseStmt(stmt->getTryBlock());
    --tryDepth_;
    for (unsigned i = 0; i < stmt->getNumHandlers(); ++i)
      TraverseStmt(stmt->getHandler(i));
    return true;
  }

  // noexcept(expr) is unevaluated: nothing in it runs.
  bool TraverseCXXNoexceptExpr(clang::CXXNoexceptExpr *) { return true; }

private:
  std::string formatSite(clang::SourceLocation loc) const {
    if (!sm_ || loc.isInvalid())
      return "";
    auto spellingLoc = sm_->getSpellingLoc(loc);
    auto fe = sm_->getFileEntryRefForID(sm_->getFileID(spellingLoc));
    if (!fe)
      return "";
    return absoluteFileName(*sm_, fe->getName()) + ":" +
           std::to_string(sm_->getSpellingLineNumber(spellingLoc));
  }

  void recordCall(std::string name, clang::SourceLocation loc) {
    add(calledFunctions, name);
    if (tryDepth_ == 0) {
      std::string site = formatSite(loc);
      if (!site.empty()) {
        auto it = std::find_if(
            unguardedCallSites.begin(), unguardedCallSites.end(),
            [&](const auto &p) { return p.first == name; });
        if (it == unguardedCallSites.end())
          unguardedCallSites.emplace_back(name, std::move(site));
      }
      add(unguardedCalls, std::move(name));
    }
  }
  static void add(std::vector<std::string> &into, std::string name) {
    if (std::find(into.begin(), into.end(), name) == into.end())
      into.push_back(std::move(name));
  }
  // The identity the call graph gives the callee; a lambda's is its
  // closure's.
  void recordUsr(const clang::FunctionDecl *callee) {
    if (!usrs_ || !sm_)
      return;
    Ident id;
    const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(callee);
    if (method && method->getParent()->isLambda() &&
        method->getOverloadedOperator() == clang::OO_Call)
      id = lambdaClosureIdentOf(const_cast<clang::SourceManager &>(*sm_),
                                method->getParent());
    else
      id = usrs_->identFor(callee);
    std::pair<std::string, std::string> entry{std::move(id.usr),
                                              callee->getQualifiedNameAsString()};
    if (std::find(calledUsrs.begin(), calledUsrs.end(), entry) ==
        calledUsrs.end())
      calledUsrs.push_back(std::move(entry));
  }
  const clang::SourceManager *sm_ = nullptr;
  UsrCache *usrs_ = nullptr;
  unsigned tryDepth_ = 0;
};

} // namespace

// __attribute__((constructor)) functions ARE static initializers (ELF
// .init_array entries): record them as hazard-walk roots. The call graph
// already has their outgoing edges, so no seed collection is needed.
void IndexerVisitor::maybeRecordConstructorFn(clang::FunctionDecl *decl) {
  if (!decl->hasAttr<clang::ConstructorAttr>() ||
      !decl->isThisDeclarationADefinition())
    return;
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(loc))
    return;
  StaticInitEntry entry;
  entry.qualifiedName = decl->getQualifiedNameAsString();
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(decl->getLocation());
  entry.dynamicInit = true;
  entry.isConstructorFn = true;
  index_.addStaticInit(entry);
}

// Resolved exception spec per declaration site. Every redeclaration is a
// site (like default arguments) — within one TU the compiler rejects
// incompatible redeclarations, so a contradiction can only exist across
// TUs, through headers no single TU includes together. The spec is stored
// RESOLVED (FunctionProtoType::canThrow), so `noexcept(MACRO)` differing
// per compile command shows up as two entries at one site. The signature
// is spec-stripped: in C++17 noexcept is part of the function type, and a
// type-derived signature would send the two sides of a divergence into
// different groups, hiding exactly what we're looking for.
void IndexerVisitor::maybeRecordExceptionSpec(clang::FunctionDecl *decl) {
  if (!decl->isExternallyVisible())
    return; // internal linkage: per-TU entities, no cross-TU contradiction
  if (decl->isDependentContext() || decl->getDescribedFunctionTemplate())
    return;
  if (decl->getTemplateSpecializationKind() ==
      clang::TSK_ImplicitInstantiation)
    return;
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(loc))
    return;
  const auto *proto = decl->getType()->getAs<clang::FunctionProtoType>();
  if (!proto)
    return;
  auto est = proto->getExceptionSpecType();
  if (est == clang::EST_Unevaluated || est == clang::EST_Uninstantiated ||
      est == clang::EST_Unparsed)
    return; // implicit specs not yet computed: nothing reliable to compare
  auto canThrow = proto->canThrow();
  if (canThrow == clang::CT_Dependent)
    return;

  ExceptionSpecEntry entry;
  entry.qualifiedName = decl->getQualifiedNameAsString();
  std::string sig = "(";
  for (unsigned i = 0; i < decl->getNumParams(); ++i) {
    if (i)
      sig += ", ";
    sig += decl->getParamDecl(i)->getType().getAsString();
  }
  sig += ")";
  if (const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(decl)) {
    if (method->isConst())
      sig += " const";
    if (method->isVolatile())
      sig += " volatile";
    if (method->getRefQualifier() == clang::RQ_LValue)
      sig += " &";
    else if (method->getRefQualifier() == clang::RQ_RValue)
      sig += " &&";
  }
  entry.signature = std::move(sig);
  entry.isNoexcept = canThrow == clang::CT_Cannot;
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(decl->getLocation());
  index_.addExceptionSpec(entry);
}

// Per-function call summary (transitive static-init-order and
// exception-escape). Rides the same parse; gated because the payload cost
// is real on large trees.
void IndexerVisitor::maybeRecordFunctionSummary(clang::FunctionDecl *decl) {
  if (!collectSummaries_)
    return;
  if (!decl->isThisDeclarationADefinition() || !decl->hasBody())
    return;
  if (decl->isDependentContext() || decl->getDescribedFunctionTemplate())
    return;
  if (decl->getTemplateSpecializationKind() ==
      clang::TSK_ImplicitInstantiation)
    return;
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(loc))
    return;

  FunctionSummaryEntry entry;
  entry.qualifiedName = decl->getQualifiedNameAsString();
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(decl->getLocation());
  if (const auto *proto = decl->getType()->getAs<clang::FunctionProtoType>())
    entry.isNoexcept = proto->canThrow() == clang::CT_Cannot;

  BodyCollector collector(&sm_);
  collector.TraverseStmt(decl->getBody());
  entry.hasUncaughtThrow = collector.hasUncaughtThrow;
  entry.calledFunctions = std::move(collector.calledFunctions);
  entry.unguardedCalls = std::move(collector.unguardedCalls);
  entry.unguardedCallSites = std::move(collector.unguardedCallSites);
  entry.uncaughtThrowSite = std::move(collector.uncaughtThrowSite);
  entry.referencedGlobals = std::move(collector.referencedGlobals);

  // Nothing to say -> no entry (a noexcept leaf with no calls and no
  // throws can never produce a diagnostic).
  if (!entry.hasUncaughtThrow && entry.calledFunctions.empty() &&
      entry.referencedGlobals.empty())
    return;
  index_.addFunctionSummary(entry);
}

// Internal-linkage static defined in a HEADER: every including TU gets a
// private copy. Recorded with the materializing TU so the analysis can
// prove duplication actually happened (>= 2 distinct TUs) instead of
// pattern-matching. Main-file statics are the normal, intended usage and
// are never recorded. Cheap and rare: always collected.
void IndexerVisitor::maybeRecordHeaderStatic(clang::VarDecl *decl) {
  if (llvm::isa<clang::ParmVarDecl>(decl) || !decl->hasGlobalStorage() ||
      decl->isStaticLocal())
    return;
  if (decl->isThisDeclarationADefinition() != clang::VarDecl::Definition)
    return;
  if (decl->getType()->isDependentType() || decl->getDescribedVarTemplate())
    return;
  if (decl->getTemplateSpecializationKind() ==
      clang::TSK_ImplicitInstantiation)
    return;
  if (decl->isExternallyVisible())
    return; // external linkage: one program-wide copy, linker-managed
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInMainFile(loc) || sm_.isInSystemHeader(loc))
    return;

  HeaderStaticEntry entry;
  entry.name = decl->getQualifiedNameAsString();
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(decl->getLocation());
  // "Effectively const" is treated as benign: const/constexpr, and the
  // ubiquitous `static const char *kName = "..."` idiom — the pointer is
  // technically mutable, but flagging pointer-to-const would drown the
  // check in idiomatic constants (documented recall tradeoff).
  clang::QualType type = decl->getType();
  entry.isConst = type.isConstQualified() || decl->isConstexpr() ||
                  (type->isPointerType() &&
                   type->getPointeeType().isConstQualified());
  if (auto mainFile = sm_.getFileEntryRefForID(sm_.getMainFileID()))
    entry.tuPaths.push_back(absoluteFileName(sm_, mainFile->getName()));
  index_.addHeaderStatic(entry);
}

bool IndexerVisitor::VisitVarDecl(clang::VarDecl *decl) {
  maybeRecordHeaderStatic(decl);

  // Static-storage-duration variable DEFINITIONS at namespace/class scope.
  // Function-local statics initialize lazily on first pass — safe, and
  // deliberately excluded. Parameters and locals have no global storage.
  if (llvm::isa<clang::ParmVarDecl>(decl) || !decl->hasGlobalStorage() ||
      decl->isStaticLocal())
    return true;
  if (decl->isThisDeclarationADefinition() != clang::VarDecl::Definition ||
      !decl->hasInit())
    return true;
  if (decl->getType()->isDependentType() || decl->getDescribedVarTemplate())
    return true;
  if (decl->getTemplateSpecializationKind() ==
      clang::TSK_ImplicitInstantiation)
    return true;
  auto loc = sm_.getSpellingLoc(decl->getLocation());
  if (sm_.isInSystemHeader(loc) || !astContext_)
    return true;

  StaticInitEntry entry;
  entry.qualifiedName = decl->getQualifiedNameAsString();
  entry.filePath = getFilePath(decl->getLocation());
  entry.line = sm_.getSpellingLineNumber(decl->getLocation());
  // constexpr/constinit and constant initializers run in the static phase
  // (compile-time image), before ALL dynamic initialization: safe as
  // dependency targets, never hazard roots.
  entry.dynamicInit =
      !decl->isConstexpr() && !decl->hasAttr<clang::ConstInitAttr>() &&
      !decl->getInit()->isConstantInitializer(
          *astContext_, decl->getType()->isReferenceType());
  if (entry.dynamicInit) {
    UsrCache usrs;
    BodyCollector collector(&sm_, &usrs);
    collector.TraverseStmt(decl->getInit());
    entry.referencedGlobals = std::move(collector.referencedGlobals);
    entry.calledFunctions = std::move(collector.calledFunctions);
    entry.calledUsrs = std::move(collector.calledUsrs);
  }
  index_.addStaticInit(entry);
  return true;
}

bool IndexerVisitor::VisitFunctionDecl(clang::FunctionDecl *decl) {
  // Skip implicit declarations (compiler-generated).
  if (decl->isImplicit())
    return true;

  // Skip deduction guides — they're handled separately.
  if (llvm::isa<clang::CXXDeductionGuideDecl>(decl))
    return true;

  // Skip function templates (we want concrete overloads).
  // Template specializations are fine.
  if (decl->getDescribedFunctionTemplate())
    return true;

  // ODR hashing wants the DEFINITION, which is frequently a redeclaration
  // — record before the first-declaration-only skip below.
  maybeRecordOdrFunction(decl);
  maybeRecordDefaultArgs(decl);
  maybeRecordConstructorFn(decl);
  maybeRecordFunctionSummary(decl);
  maybeRecordExceptionSpec(decl);

  // Only index definitions or the first declaration to avoid duplicates
  // from multiple includes. We prefer to index every unique declaration
  // since different headers may declare different overloads.
  if (decl->getPreviousDecl())
    return true;

  // Internal-linkage functions (static or inside an anonymous namespace) are
  // TU-private and can never participate in cross-TU ADL resolution.
  if (!decl->isExternallyVisible())
    return true;

  FunctionOverloadEntry entry;
  entry.qualifiedName = decl->getQualifiedNameAsString();
  entry.headerPath = getFilePath(decl->getLocation());
  entry.returnType = decl->getReturnType().getAsString();
  entry.sourceLine = sm_.getSpellingLineNumber(decl->getLocation());

  for (const auto *param : decl->parameters()) {
    entry.paramTypes.push_back(param->getType().getAsString());
  }

  index_.addFunctionOverload(std::move(entry));
  return true;
}

bool IndexerVisitor::VisitCXXDeductionGuideDecl(
    clang::CXXDeductionGuideDecl *decl) {
  if (decl->isImplicit())
    return true;

  // Skip redeclarations.
  if (decl->getPreviousDecl())
    return true;

  // Internal-linkage deduction guides (e.g. inside an anonymous namespace) are
  // TU-private and can never participate in cross-TU CTAD resolution.
  if (!decl->isExternallyVisible())
    return true;

  DeductionGuideEntry entry;
  entry.templateName = decl->getDeducedTemplate()->getQualifiedNameAsString();
  entry.headerPath = getFilePath(decl->getLocation());
  entry.deducedType = decl->getReturnType().getAsString();
  entry.sourceLine = sm_.getSpellingLineNumber(decl->getLocation());

  for (const auto *param : decl->parameters()) {
    entry.paramTypes.push_back(param->getType().getAsString());
  }

  index_.addDeductionGuide(std::move(entry));
  return true;
}

namespace {

std::string summarizeSpecialization(
    const clang::ClassTemplateSpecializationDecl *spec,
    const clang::ASTContext &ctx, const clang::SourceManager &sm) {
  if (!spec->isCompleteDefinition())
    return "explicit specialization declaration";

  clang::PrintingPolicy policy(ctx.getLangOpts());
  policy.SuppressTagKeyword = true;

  if (spec->getNumBases() > 0) {
    std::string basesStr;
    for (const auto &base : spec->bases()) {
      if (!basesStr.empty())
        basesStr += ", ";
      basesStr += base.getType().getAsString(policy);
    }
    return "specialization inheriting " + basesStr;
  }

  auto braceRange = spec->getBraceRange();
  if (braceRange.isValid()) {
    llvm::StringRef raw = clang::Lexer::getSourceText(
        clang::CharSourceRange::getTokenRange(braceRange), sm,
        ctx.getLangOpts());
    if (!raw.empty()) {
      std::string collapsed;
      collapsed.reserve(raw.size());
      bool inSpace = false;
      for (char c : raw) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
          if (!inSpace && !collapsed.empty()) {
            collapsed.push_back(' ');
            inSpace = true;
          }
        } else {
          collapsed.push_back(c);
          inSpace = false;
        }
      }
      while (!collapsed.empty() && collapsed.back() == ' ')
        collapsed.pop_back();
      if (collapsed.size() > 80)
        collapsed = collapsed.substr(0, 74) + " ... }";
      return "explicit specialization body " + collapsed;
    }
  }

  std::string members;
  for (const auto *d : spec->decls()) {
    if (d->isImplicit())
      continue;
    if (const auto *nd = llvm::dyn_cast<clang::NamedDecl>(d)) {
      std::string name = nd->getNameAsString();
      if (name.empty())
        continue;
      if (!members.empty())
        members += "; ";
      if (llvm::isa<clang::FunctionDecl>(nd))
        name += "(...)";
      members += name;
    }
  }
  if (!members.empty())
    return "explicit specialization body { " + members + " }";
  return "explicit specialization body {}";
}

} // namespace

bool IndexerVisitor::VisitCXXRecordDecl(clang::CXXRecordDecl *decl) {
  // Only record complete, non-implicit class definitions. Forward
  // declarations and implicit decls have no base list to walk.
  if (decl->isImplicit())
    return true;
  maybeRecordOdrClass(decl);
  maybeRecordAbiLayout(decl);

  // Explicit (full) class template specializations — recorded even when
  // declaration-only, and BEFORE the definition guards below: the
  // specialization-visibility check cares that the declaration exists at
  // all. Partial specializations are patterns, not concrete arguments, and
  // are out of scope.
  if (const auto *spec =
          llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(decl)) {
    if (spec->getSpecializationKind() == clang::TSK_ExplicitSpecialization &&
        !llvm::isa<clang::ClassTemplatePartialSpecializationDecl>(spec) &&
        spec->isExternallyVisible() && astContext_ &&
        !sm_.isInSystemHeader(sm_.getSpellingLoc(spec->getLocation()))) {
      SpecializationEntry entry;
      entry.templateName =
          spec->getSpecializedTemplate()->getQualifiedNameAsString();
      entry.argsString =
          formatTemplateArgs(spec->getTemplateArgs(), *astContext_);
      entry.headerPath = getFilePath(spec->getLocation());
      entry.line = sm_.getSpellingLineNumber(spec->getLocation());
      entry.resolutionSummary =
          summarizeSpecialization(spec, *astContext_, sm_);
      index_.addSpecialization(entry);
    }
  }
  if (!decl->hasDefinition())
    return true;
  if (decl->getDefinition() != decl)
    return true;

  std::string derived =
      normalizeTypeForMatching(decl->getQualifiedNameAsString());

  auto &rels = index_.mutableTypeRelations();
  for (const auto &base : decl->bases()) {
    const clang::CXXRecordDecl *baseDecl =
        base.getType()->getAsCXXRecordDecl();
    if (!baseDecl)
      continue;
    std::string baseName =
        normalizeTypeForMatching(baseDecl->getQualifiedNameAsString());
    rels.addBase(derived, baseName);
  }
  return true;
}

bool IndexerVisitor::VisitCXXConstructorDecl(clang::CXXConstructorDecl *decl) {
  if (decl->isImplicit())
    return true;
  if (decl->isExplicit())
    return true;
  // Templates are not modelled — the scorer doesn't do deduction.
  if (decl->getDescribedFunctionTemplate())
    return true;

  // A non-explicit single-parameter ctor (or one where every extra parameter
  // has a default) creates an implicit converting edge: `ToType` is
  // constructible from `FromType` without user intervention.
  unsigned required = decl->getMinRequiredArguments();
  if (required != 1)
    return true;
  if (decl->getNumParams() < 1)
    return true;

  const auto *parent = decl->getParent();
  if (!parent)
    return true;

  std::string toType =
      normalizeTypeForMatching(parent->getQualifiedNameAsString());
  std::string fromType = normalizeTypeForMatching(
      decl->getParamDecl(0)->getType().getCanonicalType().getAsString());

  index_.mutableTypeRelations().addCtorEdge(std::move(toType),
                                            std::move(fromType));
  return true;
}

bool IndexerVisitor::VisitCXXConversionDecl(clang::CXXConversionDecl *decl) {
  if (decl->isImplicit())
    return true;
  if (decl->isExplicit())
    return true;
  if (decl->getDescribedFunctionTemplate())
    return true;

  const auto *parent = decl->getParent();
  if (!parent)
    return true;

  std::string fromType =
      normalizeTypeForMatching(parent->getQualifiedNameAsString());
  std::string toType = normalizeTypeForMatching(
      decl->getConversionType().getCanonicalType().getAsString());

  index_.mutableTypeRelations().addConvOpEdge(std::move(fromType),
                                              std::move(toType));
  return true;
}

void IndexerVisitor::setASTContext(clang::ASTContext *ctx) {
  astContext_ = ctx;
}

bool IndexerVisitor::VisitCXXMethodDecl(clang::CXXMethodDecl *decl) {
  if (decl->isImplicit())
    return true;

  if (!decl->isThisDeclarationADefinition())
    return true;

  if (decl->getPreviousDecl())
    return true;

  auto *parent = llvm::dyn_cast<clang::CXXRecordDecl>(decl->getParent());
  if (!parent)
    return true;

  CoveragePropertyEntry entry;
  entry.qualifiedName = decl->getQualifiedNameAsString();
  entry.headerPath = getFilePath(decl->getLocation());
  entry.sourceLine = sm_.getSpellingLineNumber(decl->getLocation());
  entry.enclosingClass = parent->getQualifiedNameAsString();

  if (astContext_)
    entry.gvaLinkage =
        static_cast<int>(astContext_->GetGVALinkageForFunction(decl));

  entry.isInlined = decl->isInlined();
  entry.isConstexpr = decl->isConstexpr();
  entry.isDefaulted = decl->isDefaulted();
  entry.isTrivial = decl->isTrivial();
  entry.isVirtual = decl->isVirtual();
  entry.isStaticMethod = decl->isStatic();
  entry.isImplicitlyInstantiable = decl->isImplicitlyInstantiable();
  entry.templatedKind = static_cast<int>(decl->getTemplatedKind());
  entry.storageClass = static_cast<int>(decl->getStorageClass());
  entry.formalLinkage =
      static_cast<int>(decl->getLinkageAndVisibility().getLinkage());

  if (auto *body = decl->getBody())
    entry.bodyStmtCount = countStmts(body);

  // Build human-readable signature.
  entry.signature = decl->getReturnType().getAsString() + " " +
                    decl->getQualifiedNameAsString() + "(";
  for (unsigned i = 0; i < decl->getNumParams(); ++i) {
    if (i > 0)
      entry.signature += ", ";
    entry.signature += decl->getParamDecl(i)->getType().getAsString();
  }
  entry.signature += ")";
  if (decl->isConst())
    entry.signature += " const";

  index_.addCoverageProperty(std::move(entry));
  return true;
}

unsigned IndexerVisitor::countStmts(const clang::Stmt *s,
                                    unsigned limit) const {
  if (!s || limit == 0)
    return 0;
  unsigned count = 1;
  for (auto *child : s->children()) {
    if (child) {
      count += countStmts(child, limit - count);
      if (count >= limit)
        return limit;
    }
  }
  return count;
}

std::string absoluteFileName(const clang::SourceManager &sm,
                             llvm::StringRef name) {
  // "<built-in>", "<scratch space>": not files.
  if (name.empty() || name.starts_with("<"))
    return name.str();
  llvm::SmallString<256> path(name);
  sm.getFileManager().makeAbsolutePath(path);
  llvm::sys::path::remove_dots(path, /*remove_dot_dot=*/true);
  return std::string(path);
}

std::string IndexerVisitor::getFilePath(clang::SourceLocation loc) const {
  auto fileEntry = sm_.getFileEntryRefForID(sm_.getFileID(
      sm_.getSpellingLoc(loc)));
  if (fileEntry)
    return absoluteFileName(sm_, fileEntry->getName());
  return "<unknown>";
}

// --- IndexerConsumer ---

IndexerConsumer::IndexerConsumer(GlobalIndex &index, clang::SourceManager &sm,
                                 bool collectOdr, bool collectSummaries,
                                 bool collectAbiLayouts,
                                 bool collectNoexceptFacts,
                                 bool collectIsaLeakFacts)
    : index_(index),
      visitor_(index, sm, collectOdr, collectSummaries, collectAbiLayouts),
      collectNoexceptFacts_(collectNoexceptFacts),
      collectIsaLeakFacts_(collectIsaLeakFacts) {}

void IndexerConsumer::HandleTranslationUnit(clang::ASTContext &context) {
  visitor_.setASTContext(&context);
  visitor_.TraverseDecl(context.getTranslationUnitDecl());
  // The TU is complete here, pending template instantiations included,
  // which the collector needs: it folds instantiated bodies into callers.
  if (collectNoexceptFacts_)
    collectNoexceptFacts(context, index_);
  if (collectIsaLeakFacts_)
    collectIsaLeakFacts(context, index_);
  if (!factChecks_.empty())
    collectFactChecks(context, factChecks_, index_.mutableCheckFacts());
  if (afterIndexing_)
    afterIndexing_(context);
}

// --- IndexerAction ---

IndexerAction::IndexerAction(GlobalIndex &index, bool collectOdr,
                             bool collectSummaries, bool collectAbiLayouts,
                             bool collectNoexceptFacts,
                             bool collectIsaLeakFacts)
    : index_(index), collectOdr_(collectOdr),
      collectSummaries_(collectSummaries),
      collectAbiLayouts_(collectAbiLayouts),
      collectNoexceptFacts_(collectNoexceptFacts),
      collectIsaLeakFacts_(collectIsaLeakFacts) {}

std::unique_ptr<clang::ASTConsumer>
IndexerAction::CreateASTConsumer(clang::CompilerInstance &ci,
                                 llvm::StringRef /*file*/) {
  auto consumer = std::make_unique<IndexerConsumer>(
      index_, ci.getSourceManager(), collectOdr_, collectSummaries_,
      collectAbiLayouts_, collectNoexceptFacts_, collectIsaLeakFacts_);
  consumer->setAfterIndexing(afterIndexing_);
  consumer->setFactChecks(factChecks_);
  return consumer;
}

// --- IndexerActionFactory ---

IndexerActionFactory::IndexerActionFactory(GlobalIndex &index, bool collectOdr,
                                           bool collectSummaries,
                                           bool collectAbiLayouts,
                                           bool collectNoexceptFacts,
                             bool collectIsaLeakFacts)
    : index_(index), collectOdr_(collectOdr),
      collectSummaries_(collectSummaries),
      collectAbiLayouts_(collectAbiLayouts),
      collectNoexceptFacts_(collectNoexceptFacts),
      collectIsaLeakFacts_(collectIsaLeakFacts) {}

std::unique_ptr<clang::FrontendAction> IndexerActionFactory::create() {
  auto action = std::make_unique<IndexerAction>(
      index_, collectOdr_, collectSummaries_, collectAbiLayouts_,
      collectNoexceptFacts_, collectIsaLeakFacts_);
  action->setAfterIndexing(afterIndexing_);
  action->setFactChecks(factChecks_);
  return action;
}

} // namespace vycor

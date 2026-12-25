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

#include "vycor/check/GlobalIndex.h"

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Tooling/Tooling.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace vycor {

// Canonical, comma-joined spelling of a template argument list. One
// definition shared by the indexer (recording explicit specializations)
// and the analyzer (matching a TU's implicit instantiations against
// them): both sides MUST print identically or the specialization-
// visibility check can't join them.
std::string formatTemplateArgs(const clang::TemplateArgumentList &args,
                               const clang::ASTContext &context);

// A file name as the frontend spelled it, made absolute against the TU's
// compile directory (the FileManager's working directory) with dots
// removed. Every path check records goes through this, so a relative
// compile-command entry (`directory: build`, `file: ../src/x.cpp`, as Meson
// writes them) or a relative -I names one file the same way in every TU
// and in the report, whatever directory check itself runs from.
std::string absoluteFileName(const clang::SourceManager &sm,
                             llvm::StringRef name);

// AST visitor that collects function overloads and deduction guides
// into a GlobalIndex.
class IndexerVisitor : public clang::RecursiveASTVisitor<IndexerVisitor> {
public:
  // collectOdr enables ODR definition-site hashing (OdrEntry) during the
  // walk; off by default so the extra per-definition ODRHash cost is only
  // paid when --odr-diag asks for it.
  IndexerVisitor(GlobalIndex &index, clang::SourceManager &sm,
                 bool collectOdr = false, bool collectSummaries = false,
                 bool collectAbiLayouts = false);

  bool VisitFunctionDecl(clang::FunctionDecl *decl);
  bool VisitVarDecl(clang::VarDecl *decl);
  bool VisitCXXDeductionGuideDecl(clang::CXXDeductionGuideDecl *decl);
  bool VisitCXXMethodDecl(clang::CXXMethodDecl *decl);
  bool VisitCXXRecordDecl(clang::CXXRecordDecl *decl);
  bool VisitCXXConstructorDecl(clang::CXXConstructorDecl *decl);
  bool VisitCXXConversionDecl(clang::CXXConversionDecl *decl);

  void setASTContext(clang::ASTContext *ctx);

private:
  GlobalIndex &index_;
  clang::SourceManager &sm_;
  clang::ASTContext *astContext_ = nullptr;
  bool collectOdr_ = false;
  bool collectSummaries_ = false;
  bool collectAbiLayouts_ = false;

  std::string getFilePath(clang::SourceLocation loc) const;
  unsigned countStmts(const clang::Stmt *s, unsigned limit = 100) const;
  void maybeRecordOdrFunction(clang::FunctionDecl *decl);
  void maybeRecordOdrClass(clang::CXXRecordDecl *decl);
  void maybeRecordAbiLayout(clang::CXXRecordDecl *decl);
  void maybeRecordDefaultArgs(clang::FunctionDecl *decl);
  void maybeRecordConstructorFn(clang::FunctionDecl *decl);
  void maybeRecordFunctionSummary(clang::FunctionDecl *decl);
  void maybeRecordHeaderStatic(clang::VarDecl *decl);
  void maybeRecordExceptionSpec(clang::FunctionDecl *decl);
};

// ASTConsumer that drives the IndexerVisitor.
class IndexerConsumer : public clang::ASTConsumer {
public:
  // collectNoexceptFacts runs the noexcept-candidate fact collector
  // (check/NoexceptFacts.h) over the finished TU, after the visitor;
  // collectIsaLeakFacts the isa-leak one (check/IsaLeak.h).
  IndexerConsumer(GlobalIndex &index, clang::SourceManager &sm,
                  bool collectOdr = false, bool collectSummaries = false,
                  bool collectAbiLayouts = false,
                  bool collectNoexceptFacts = false,
                  bool collectIsaLeakFacts = false);
  void HandleTranslationUnit(clang::ASTContext &context) override;

  // Called with the finished TU after everything above ran: the place for
  // a reader of the same parse that is not part of the index (the phase-2
  // probe, check/TuProbe.h).
  using AfterIndexing = std::function<void(clang::ASTContext &)>;
  void setAfterIndexing(AfterIndexing fn) { afterIndexing_ = std::move(fn); }

  // The fact checks (check/FactCheck.h) whose collectors run over the
  // finished TU.
  void setFactChecks(std::vector<std::string> names) {
    factChecks_ = std::move(names);
  }

private:
  GlobalIndex &index_;
  IndexerVisitor visitor_;
  std::vector<std::string> factChecks_;
  bool collectNoexceptFacts_ = false;
  bool collectIsaLeakFacts_ = false;
  AfterIndexing afterIndexing_;
};

// FrontendAction that creates an IndexerConsumer.
class IndexerAction : public clang::ASTFrontendAction {
public:
  explicit IndexerAction(GlobalIndex &index, bool collectOdr = false,
                         bool collectSummaries = false,
                         bool collectAbiLayouts = false,
                         bool collectNoexceptFacts = false,
                  bool collectIsaLeakFacts = false);
  std::unique_ptr<clang::ASTConsumer>
  CreateASTConsumer(clang::CompilerInstance &ci, llvm::StringRef file) override;

  void setAfterIndexing(IndexerConsumer::AfterIndexing fn) {
    afterIndexing_ = std::move(fn);
  }
  void setFactChecks(std::vector<std::string> names) {
    factChecks_ = std::move(names);
  }

private:
  GlobalIndex &index_;
  bool collectOdr_ = false;
  bool collectSummaries_ = false;
  bool collectAbiLayouts_ = false;
  bool collectNoexceptFacts_ = false;
  bool collectIsaLeakFacts_ = false;
  IndexerConsumer::AfterIndexing afterIndexing_;
  std::vector<std::string> factChecks_;
};

// Factory for creating IndexerActions, for use with ClangTool.
class IndexerActionFactory : public clang::tooling::FrontendActionFactory {
public:
  explicit IndexerActionFactory(GlobalIndex &index, bool collectOdr = false,
                                bool collectSummaries = false,
                                bool collectAbiLayouts = false,
                                bool collectNoexceptFacts = false,
                  bool collectIsaLeakFacts = false);
  std::unique_ptr<clang::FrontendAction> create() override;

  // Every action the factory creates runs `fn` at the end of its TU (see
  // IndexerConsumer::setAfterIndexing).
  void setAfterIndexing(IndexerConsumer::AfterIndexing fn) {
    afterIndexing_ = std::move(fn);
  }
  void setFactChecks(std::vector<std::string> names) {
    factChecks_ = std::move(names);
  }

private:
  GlobalIndex &index_;
  bool collectOdr_ = false;
  bool collectSummaries_ = false;
  bool collectAbiLayouts_ = false;
  bool collectNoexceptFacts_ = false;
  bool collectIsaLeakFacts_ = false;
  IndexerConsumer::AfterIndexing afterIndexing_;
  std::vector<std::string> factChecks_;
};

} // namespace vycor

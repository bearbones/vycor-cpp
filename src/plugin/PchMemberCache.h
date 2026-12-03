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

#include "clang/Basic/Version.h"

#if CLANG_VERSION_MAJOR >= 21
#include "vycor/callgraph/AtomicFile.h"
#include "vycor/callgraph/CompilerWritten.h"

#include "clang/AST/ASTMutationListener.h"
#include "clang/Basic/FileManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendPluginRegistry.h"
#include "clang/Frontend/MultiplexConsumer.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Serialization/ASTReader.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/BLAKE3.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

namespace vycor {
namespace {

// Keep one replaceable table beside the compiler's objects. The content
// hash inside the table identifies its PCH even when two projects use the
// same output directory. A compiler with a different PCH can always index
// from its own AST while another compiler holds the writer lock.
inline std::string
objectPchMemberTable(const clang::CompilerInstance &compiler) {
  const auto &options = compiler.getFrontendOpts();
  // Other frontend actions can observe or mutate the imported declarations.
  if (options.Plugins.size() != 1 || !options.AddPluginActions.empty() ||
      !llvm::hasSingleElement(clang::FrontendPluginRegistry::entries()) ||
      options.ProgramAction != clang::frontend::EmitObj ||
      options.OutputFile.empty() || options.OutputFile == "-" ||
      !compiler.getLangOpts().CPlusPlus || compiler.getLangOpts().Modules ||
      compiler.getPreprocessorOpts().ImplicitPCHInclude.empty())
    return {};
  namespace fs = llvm::sys::fs;
  namespace path = llvm::sys::path;
  fs::file_status status;
  llvm::SmallString<256> output(options.OutputFile);
  compiler.getFileManager().makeAbsolutePath(output);
  if (!path::is_absolute(output))
    return {};
  if (!fs::status(output, status) && !fs::is_regular_file(status))
    return {};
  llvm::SmallString<256> folder(path::parent_path(output));
  // A driver linking source files can place its intermediate objects in a
  // system-wide temporary directory. Skip world-writable output areas.
  if (fs::status(folder, status) || !fs::is_directory(status) ||
      (status.permissions() & fs::others_write) != fs::no_perms)
    return {};
  path::append(folder, ".vycor",
               "pch-members-v1-clang" + std::to_string(CLANG_VERSION_MAJOR) +
                   ".cache");
  return folder.str().str();
}

class PchFactCache {
  using Digest = std::array<uint8_t, 32>;
  static constexpr size_t HeaderBytes = 4 + 2 * Digest{}.size();
  Digest pch_{};
  std::string path_;
  std::unique_ptr<IndexWriteLock> writer_;
  std::unique_ptr<llvm::MemoryBuffer> contents_;
  PackedPchRoots view_;

  static Digest hash(llvm::StringRef bytes) {
    llvm::BLAKE3 digest;
    digest.update(bytes);
    return digest.final();
  }
  bool load() {
    llvm::sys::fs::file_status status;
    if (llvm::sys::fs::status(path_, status) ||
        !llvm::sys::fs::is_regular_file(status) ||
        status.getSize() < HeaderBytes || status.getSize() > (32u << 20))
      return false;
    auto file = llvm::MemoryBuffer::getFile(path_, false, false);
    if (!file || (*file)->getBufferSize() < HeaderBytes ||
        (*file)->getBufferSize() > (32u << 20))
      return false;
    auto owned = llvm::MemoryBuffer::getMemBufferCopy((*file)->getBuffer());
    auto bytes = owned->getBuffer();
    if (bytes.take_front(4) != "VYR1" ||
        std::memcmp(bytes.data() + 4, pch_.data(), pch_.size()))
      return false;
    const auto payload = bytes.drop_front(HeaderBytes);
    const Digest checksum = hash(payload);
    if (std::memcmp(bytes.data() + 4 + pch_.size(), checksum.data(),
                    checksum.size()) ||
        !view_.bind(std::string_view(payload.data(), payload.size())))
      return false;
    contents_ = std::move(owned);
    return true;
  }

public:
  enum Role { Hit, Train, Busy, Unavailable };
  explicit PchFactCache(std::string path) : path_(std::move(path)) {}
  Role open(llvm::StringRef pchBytes) {
    pch_ = hash(pchBytes);
    if (load())
      return Hit;
    bool busy = false;
    writer_ = IndexWriteLock::acquire(path_, false, nullptr, &busy);
    if (!writer_)
      return busy ? Busy : Unavailable;
    if (load()) {
      writer_.reset();
      return Hit;
    }
    removeStaleAtomicTemps(path_);
    return Train;
  }
  bool shouldTrain() const { return bool(writer_); }
  const PackedPchRoots &view() const { return view_; }
  bool publish(const PchMemberTraining &training) {
    if (!writer_)
      return false;
    std::vector<uint8_t> bytes;
    bool published = false;
    if (training.encode(bytes)) {
      const llvm::StringRef payload(
          reinterpret_cast<const char *>(bytes.data()), bytes.size());
      const Digest checksum = hash(payload);
      published = writeFileAtomically(
          path_,
          [&](llvm::raw_ostream &out) {
            out.write("VYR1", 4);
            out.write(reinterpret_cast<const char *>(pch_.data()), pch_.size());
            out.write(reinterpret_cast<const char *>(checksum.data()),
                      checksum.size());
            out.write(payload.data(), payload.size());
          },
          nullptr, false);
    }
    writer_.reset();
    return published;
  }
};

class NativePchMemberGuard final : public clang::ASTConsumer,
                                   public clang::ASTMutationListener {
  clang::CompilerInstance &compiler_;
  llvm::DenseSet<const clang::FunctionDecl *> functions_;
  llvm::DenseSet<uint64_t> changed_;
  PchFactCache cache_;
  unsigned declarationCount_ = 0;
  bool observing_ = true;
  bool verbose_;

  void note(const clang::Decl *decl) {
    if (!observing_)
      return;
    if (const auto *fn = llvm::dyn_cast_or_null<clang::FunctionDecl>(decl))
      functions_.insert(fn);
  }

public:
  PchMemberLookup lookup;
  std::unique_ptr<PchMemberTraining> startTraining(clang::ASTContext &ctx) {
    if (!cache_.shouldTrain() || compiler_.getDiagnostics().hasErrorOccurred())
      return nullptr;
    return std::make_unique<PchMemberTraining>(ctx, declarationCount_);
  }
  void publishTraining(const PchMemberTraining &training) {
    if (!compiler_.getDiagnostics().hasErrorOccurred() &&
        cache_.publish(training) && verbose_)
      llvm::errs() << "vycor-megascope plugin: saved PCH member table\n";
  }
  NativePchMemberGuard(clang::CompilerInstance &compiler, std::string path,
                       bool verbose)
      : compiler_(compiler), cache_(std::move(path)), verbose_(verbose) {}
  clang::ASTMutationListener *GetASTMutationListener() override { return this; }
  bool HandleTopLevelDecl(clang::DeclGroupRef group) override {
    for (const auto *decl : group)
      note(decl);
    return true;
  }
  void HandleInterestingDecl(clang::DeclGroupRef group) override {
    for (const auto *decl : group)
      note(decl);
    ASTConsumer::HandleInterestingDecl(group);
  }
  void HandleInlineFunctionDefinition(clang::FunctionDecl *fn) override {
    note(fn);
  }
  void
  HandleCXXImplicitFunctionInstantiation(clang::FunctionDecl *fn) override {
    note(fn);
  }
  void InstantiationRequested(const clang::ValueDecl *decl) override {
    note(decl);
  }
  void FunctionDefinitionInstantiated(const clang::FunctionDecl *fn) override {
    note(fn);
  }
  void AddedCXXTemplateSpecialization(const clang::FunctionTemplateDecl *,
                                      const clang::FunctionDecl *fn) override {
    note(fn);
  }
  void CompletedImplicitDefinition(const clang::FunctionDecl *fn) override {
    note(fn);
  }

  void HandleTranslationUnit(clang::ASTContext &ctx) override {
    using namespace clang;
    observing_ = false;
    auto reader = compiler_.getASTReader();
    if (!ctx.getLangOpts().CPlusPlus || ctx.getLangOpts().Modules || !reader ||
        reader->getDeserializationListener() ||
        ctx.getExternalSource() != reader.get() ||
        reader->getModuleManager().size() != 1)
      return;
    auto &module = reader->getModuleManager().getPrimaryModule();
    if (module.Kind != serialization::MK_PCH || module.Index != 0 ||
        !module.Buffer)
      return;
    const auto role = cache_.open(module.Buffer->getBuffer());
    if (role != PchFactCache::Hit) {
      if (role == PchFactCache::Train)
        declarationCount_ = module.LocalNumDecls;
      return;
    }
    if (verbose_)
      llvm::errs() << "vycor-megascope plugin: reused PCH member table\n";

    llvm::DenseSet<const CXXRecordDecl *> seen;
    llvm::SmallVector<const CXXRecordDecl *, 128> records;
    records.reserve(std::min<unsigned>(module.LocalNumDecls, 65536));
    auto addRecord = [&](const Decl *decl) {
      if (const auto *r = llvm::dyn_cast<CXXRecordDecl>(decl))
        if (seen.insert(r).second)
          records.push_back(r);
    };
    // Record the already materialized pool before querying any function
    // specialization state. Raw member iteration below loads no lexical lists.
    for (unsigned i = 0; i < module.LocalNumDecls; ++i) {
      if (const auto *decl =
              reader->GetExistingDecl(GlobalDeclID(module.Index + 1, i))) {
        if (const auto *fn = llvm::dyn_cast<FunctionDecl>(decl))
          functions_.insert(fn);
        addRecord(decl);
      }
    }
    for (size_t i = 0; i < records.size(); ++i) {
      for (const auto *member : records[i]->noload_decls()) {
        if (member->isFromASTFile())
          continue;
        if (const auto *fn = llvm::dyn_cast<FunctionDecl>(member))
          functions_.insert(fn);
        addRecord(member);
      }
    }
    bool unresolved = false;
    for (const auto *fn : functions_) {
      if (fn->getTemplateSpecializationKind() !=
          TSK_ExplicitInstantiationDefinition)
        continue;
      bool matched = false;
      for (const DeclContext *dc = fn->getDeclContext(); dc;
           dc = dc->getParent()) {
        const auto *record = llvm::dyn_cast<CXXRecordDecl>(dc);
        const auto *def = record ? record->getDefinition() : nullptr;
        if (!def)
          continue;
        const auto gid = def->getGlobalID().getRawValue();
        if ((gid >> 32) == 1) {
          changed_.insert(gid);
          matched = true;
        }
      }
      if (!matched && llvm::isa<CXXMethodDecl>(fn))
        unresolved = true;
    }
    lookup.bind(ctx, cache_.view(), changed_, unresolved);
  }
};

} // namespace
} // namespace vycor
#endif

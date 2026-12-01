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
#include "vycor/callgraph/PchMemberTable.h"
#include "llvm/ADT/DenseSet.h"
#include <algorithm>
#include <cstdint>
#include <vector>
#endif

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"

// The code the compiler writes on its own, as both bake visitors read it:
// the call-graph edge visitor (CallGraphBuilder) and the symbol reference
// visitor (ReferenceVisitor). One enumeration, so a constructor or
// destructor the compiler calls is the same call in both.

namespace vycor {

// Both frontend consumers belong to the same compilation. The observer owns
// the verified bytes and exclusions until the index consumer finishes its bake.
class PchMemberLookup {
#if CLANG_VERSION_MAJOR >= 21
  inline static thread_local PchMemberLookup *active_ = nullptr;
  const clang::ASTContext *context_ = nullptr;
  const llvm::DenseSet<uint64_t> *excluded_ = nullptr;
  PackedPchRoots view_;
  bool rejectAll_ = true;

public:
  void bind(const clang::ASTContext &ctx, PackedPchRoots view,
            const llvm::DenseSet<uint64_t> &excluded, bool rejectAll) {
    view_ = view;
    context_ = &ctx;
    excluded_ = &excluded;
    rejectAll_ = rejectAll;
  }
  class Scope {
    PchMemberLookup *previous_;

  public:
    Scope(const clang::ASTContext &ctx, PchMemberLookup *binding)
        : previous_(active_) {
      active_ = binding && binding->context_ == &ctx ? binding : nullptr;
    }
    ~Scope() { active_ = previous_; }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
  };
  static bool activeFor(const clang::ASTContext *ctx) noexcept {
    return active_ && active_->context_ == ctx;
  }
  static bool omit(const clang::CXXRecordDecl *record) {
    auto *binding = active_;
    if (!binding || binding->context_ != &record->getASTContext() ||
        !record->isFromASTFile())
      return false;
    const uint64_t id = record->getGlobalID().getRawValue();
    if (id >> 32 != 1)
      return false;
    if (binding->rejectAll_ ||
        !binding->view_.contains(id, record->getLocation().getRawEncoding(),
                                 uint32_t(record->getKind())) ||
        (!binding->excluded_->empty() && binding->excluded_->contains(id)))
      return false;
    return true;
  }
#else
public:
  static constexpr bool activeFor(const clang::ASTContext *) noexcept {
    return false;
  }
  static constexpr bool omit(const clang::CXXRecordDecl *) noexcept {
    return false;
  }
#endif
};

// A special member the compiler defines: implicit, or defaulted on its
// first declaration.
[[nodiscard]] inline bool
isCompilerWrittenSpecialMember(const clang::FunctionDecl *fn) {
  // The operator== a defaulted operator<=> declares, member or friend.
  if (fn->isImplicit() && fn->isDefaulted())
    return true;
  // `using Base::Base;` declares derived constructors the compiler writes.
  if (const auto *ctor = llvm::dyn_cast<clang::CXXConstructorDecl>(fn))
    if (ctor->isImplicit() && ctor->isInheritingConstructor())
      return true;
  const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(fn);
  if (!method || method->isUserProvided())
    return false;
  if (llvm::isa<clang::CXXConstructorDecl>(method) ||
      llvm::isa<clang::CXXDestructorDecl>(method))
    return true;
  return method->isCopyAssignmentOperator() ||
         method->isMoveAssignmentOperator();
}

// The definition whose body an instantiation or implicit member holds, or
// null when there is none to read.
[[nodiscard]] inline const clang::FunctionDecl *
readableDefinition(const clang::FunctionDecl *fn) {
  const clang::FunctionDecl *def = nullptr;
  if (!fn->isDefined(def) || !def || def->isInvalidDecl() ||
      def->isDependentContext() || def->isDeleted())
    return nullptr;
  return def;
}

// The destructor that destroying an object of `type` (an array: each
// element) runs, or null when it runs none: a trivial destructor, a
// reference, a dependent or incomplete type, a deleted destructor.
[[nodiscard]] inline const clang::CXXDestructorDecl *
destructorRunFor(const clang::ASTContext &ctx, clang::QualType type) {
  if (type.isNull() || type->isReferenceType() ||
      type->isInstantiationDependentType())
    return nullptr;
  const clang::CXXRecordDecl *cls =
      ctx.getBaseElementType(type)->getAsCXXRecordDecl();
  if (!cls || !cls->hasDefinition())
    return nullptr;
  cls = cls->getDefinition();
  if (cls->isInvalidDecl() || cls->isDependentContext() ||
      cls->hasTrivialDestructor())
    return nullptr;
  const clang::CXXDestructorDecl *dtor = cls->getDestructor();
  return dtor && !dtor->isDeleted() ? dtor : nullptr;
}

// After its body a destructor destroys the members, then the bases (the
// complete-object destructor also the virtual bases): `visit(type)` for
// each, in that order. Returns false, visiting nothing, for a class whose
// layout cannot be read (incomplete, invalid, dependent) or a union.
template <typename Visit>
bool forEachDestroyedSubobject(const clang::CXXDestructorDecl *dtor,
                               Visit &&visit) {
  const clang::CXXRecordDecl *cls = dtor->getParent();
  if (!cls->hasDefinition())
    return false;
  cls = cls->getDefinition();
  if (cls->isInvalidDecl() || cls->isDependentContext() || cls->isUnion())
    return false;
  for (const clang::FieldDecl *field : cls->fields())
    visit(field->getType());
  for (const clang::CXXBaseSpecifier &base : cls->bases())
    if (!base.isVirtual())
      visit(base.getType());
  for (const clang::CXXBaseSpecifier &base : cls->vbases())
    visit(base.getType());
  return true;
}

namespace detail {

// The members of `cls` and of its nested classes that are explicit
// instantiation definitions.
template <typename Visit>
void forEachExplicitMember(const clang::CXXRecordDecl *cls, Visit &visit) {
  if (cls->isInvalidDecl() || cls->isDependentContext())
    return;
  for (const clang::Decl *member : cls->decls()) {
    if (const auto *nested = llvm::dyn_cast<clang::CXXRecordDecl>(member)) {
      if (!nested->isInjectedClassName() &&
          nested->isThisDeclarationADefinition())
        forEachExplicitMember(nested, visit);
      continue;
    }
    // Member templates: `template void Box<A>::put<int>(int);`,
    // `template void Outer<A>::In<int>::f();`.
    if (const auto *tmpl =
            llvm::dyn_cast<clang::FunctionTemplateDecl>(member)) {
      for (const clang::FunctionDecl *spec : tmpl->specializations())
        if (spec->getTemplateSpecializationKind() ==
            clang::TSK_ExplicitInstantiationDefinition)
          visit(spec);
      continue;
    }
    if (const auto *tmpl = llvm::dyn_cast<clang::ClassTemplateDecl>(member)) {
      for (const clang::ClassTemplateSpecializationDecl *spec :
           tmpl->specializations())
        if (const clang::CXXRecordDecl *def = spec->getDefinition())
          forEachExplicitMember(def, visit);
      continue;
    }
    const auto *method = llvm::dyn_cast<clang::CXXMethodDecl>(member);
    if (method && !method->isImplicit() &&
        method->getTemplateSpecializationKind() ==
            clang::TSK_ExplicitInstantiationDefinition)
      visit(method);
  }
}

} // namespace detail

#if CLANG_VERSION_MAJOR >= 21
// Materialize the identity and emission state while the first compiler does
// its ordinary complete index. A nested index has its own AST and scope.
class PchMemberTraining {
  struct Entry {
    uint32_t location = 0, kind = 0;
  };
  static constexpr uint32_t Positive = UINT32_MAX;
  const clang::ASTContext &context_;
  std::vector<Entry> entries_;
  PchMemberTraining *previous_;
  inline static thread_local PchMemberTraining *active_ = nullptr;

public:
  PchMemberTraining(const clang::ASTContext &context, unsigned count)
      : context_(context), entries_(std::min(count, 1u << 21)),
        previous_(active_) {
    active_ = this;
  }
  PchMemberTraining(const PchMemberTraining &) = delete;
  PchMemberTraining &operator=(const PchMemberTraining &) = delete;
  ~PchMemberTraining() { active_ = previous_; }

  template <class Visit>
  static void walk(const clang::CXXRecordDecl *def, Visit &visit) {
    auto *training = active_;
    if (!training || &def->getASTContext() != &training->context_ ||
        !def->isFromASTFile()) {
      detail::forEachExplicitMember(def, visit);
      return;
    }
    const auto gid = def->getGlobalID().getRawValue();
    const auto local = static_cast<uint32_t>(gid);
    if (gid >> 32 != 1 || local >= training->entries_.size()) {
      detail::forEachExplicitMember(def, visit);
      return;
    }
    auto &entry = training->entries_[local];
    bool emitted = false;
    auto observe = [&](const clang::FunctionDecl *fn) {
      emitted = true;
      visit(fn);
    };
    detail::forEachExplicitMember(def, observe);
    const uint32_t kind = uint32_t(def->getKind()) + 1;
    const uint32_t location = def->getLocation().getRawEncoding();
    if (emitted ||
        (entry.kind && (entry.kind != kind || entry.location != location))) {
      entry.kind = Positive;
    } else {
      entry = {location, kind};
    }
  }

  bool encode(std::vector<uint8_t> &bytes) const {
    size_t rows = 0;
    uint32_t highest = 0;
    for (uint32_t i = 0; i < entries_.size(); ++i) {
      if (entries_[i].kind && entries_[i].kind != Positive) {
        ++rows;
        highest = i;
      }
    }
    PackedPchEncoder encoder(highest, rows);
    for (uint32_t i = 0; i < entries_.size(); ++i) {
      const auto &entry = entries_[i];
      if (entry.kind && entry.kind != Positive &&
          !encoder.add((uint64_t{1} << 32) | i, entry.location, entry.kind - 1))
        return false;
    }
    return encoder.finish(bytes);
  }
};
#endif

// The functions an explicit instantiation definition of (a specialization
// of) `tmpl` makes the TU emit, called or not: `visit(fn)` for each. Found
// through the template's specializations, since an explicit instantiation
// of a function or of a member leaves no declaration in the enclosing
// context. Visits nothing unless `tmpl` is the canonical declaration, so a
// redeclared template is enumerated once.
template <typename Visit>
void forEachExplicitInstantiation(const clang::FunctionTemplateDecl *tmpl,
                                  Visit &&visit) {
  if (tmpl != tmpl->getCanonicalDecl())
    return;
  for (const clang::FunctionDecl *spec : tmpl->specializations())
    if (spec->getTemplateSpecializationKind() ==
        clang::TSK_ExplicitInstantiationDefinition)
      visit(spec);
}

template <typename Visit>
void forEachExplicitInstantiation(const clang::ClassTemplateDecl *tmpl,
                                  Visit &&visit) {
  if (tmpl != tmpl->getCanonicalDecl())
    return;
  for (const clang::ClassTemplateSpecializationDecl *spec :
       tmpl->specializations())
    if (const clang::CXXRecordDecl *def = spec->getDefinition())
      if (!PchMemberLookup::omit(def)) {
#if CLANG_VERSION_MAJOR >= 21
        PchMemberTraining::walk(def, visit);
#else
        detail::forEachExplicitMember(def, visit);
#endif
      }
}

} // namespace vycor

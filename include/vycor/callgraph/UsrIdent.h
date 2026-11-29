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

#include "clang/AST/Decl.h"
#include "clang/Index/USRGeneration.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"

#include <cstddef>
#include <deque>
#include <string>

namespace clang {
class SourceManager;
} // namespace clang

namespace vycor {

// Node identity pair (design doc docs/design-f8-usr-identity.md): `usr` is
// the canonical identity that keys the graph (unique, cross-TU-stable,
// signature-encoding); `display` is the human-facing qualified name.
struct Ident {
  std::string usr;
  std::string display;
};

// The function a throw expression is recorded as calling: the runtime
// entry point the compiler emits a call to (`__cxa_throw`, or
// `__cxa_rethrow` for a bare `throw;`). No declaration of it is in the
// TU, so the identity is spelled here: the USR a declaration of that C
// function would have.
inline Ident throwCalleeIdent(bool rethrow) {
  return rethrow ? Ident{"c:@F@__cxa_rethrow", "__cxa_rethrow"}
                 : Ident{"c:@F@__cxa_throw", "__cxa_throw"};
}

// Memoize declaration identities for one AST. The sequential visitors of a
// combined bake share this cache. Deque entries keep stable addresses when
// new declarations grow the lookup table.
class UsrCache {
public:
  UsrCache() = default;
  UsrCache(const UsrCache &) = default;
  UsrCache(UsrCache &&) = default;
  UsrCache &operator=(UsrCache &&) = default;
  UsrCache &operator=(const UsrCache &other) {
    // Replace the slot map and its storage together if copying succeeds.
    if (this != &other)
      *this = UsrCache(other);
    return *this;
  }

  const Ident &identFor(const clang::NamedDecl *decl) {
    auto it = memo_.find(decl);
    if (it != memo_.end())
      return identities_[it->second];
    Ident id;
    id.display = decl->getQualifiedNameAsString();
    llvm::SmallString<128> buf;
    // generateUSRForDecl returns true on FAILURE.
    if (clang::index::generateUSRForDecl(decl, buf))
      id.usr = "vycor-synth:" + id.display;
    else
      id.usr = std::string(buf.str());
    const std::size_t slot = identities_.size();
    identities_.push_back(std::move(id));
    memo_.try_emplace(decl, slot);
    return identities_.back();
  }

private:
  llvm::DenseMap<const clang::Decl *, std::size_t> memo_;
  std::deque<Ident> identities_;
};

// Identity of a lambda's call operator, the one the call graph gives its
// node: the closure's spelling location plus the qualified name of the
// nearest enclosing function that is not itself a lambda ("" at file scope).
// `loc` is the closure class's begin location.
Ident lambdaClosureIdent(clang::SourceManager &sm, clang::SourceLocation loc,
                         const std::string &enclosing);

// The same identity found from the closure alone: its enclosing function
// is the nearest one in its declaration contexts that is not a lambda's.
Ident lambdaClosureIdentOf(clang::SourceManager &sm,
                           const clang::CXXRecordDecl *closure);

} // namespace vycor

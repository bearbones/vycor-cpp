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

#include "vycor/check/FactCheck.h"

namespace vycor {

// ============================================================================
// allocator-mismatch (docs/checks/allocator-mismatch.md): memory released
// by a function of another family than the one that allocated it, with the
// allocation and the release in different functions or TUs.
//
// collect records, per TU, where pointer values come from and where they
// are released:
//   - every value stored to a pointer field, and every value a function
//     returns, as a set of sources: an allocation family, another field,
//     another function's result, or unknown;
//   - every release: free, delete, delete[], kfree, ..., or a parameter
//     handed to a function that releases it.
// analyze closes both over the whole program and reports a release whose
// sources are all known and none of which the releasing family accepts.
// ============================================================================

void collectAllocatorFacts(clang::ASTContext &context, FactWriter &out);
void analyzeAllocators(const FactCheckInput &input,
                       std::vector<Diagnostic> &diagnostics);

} // namespace vycor

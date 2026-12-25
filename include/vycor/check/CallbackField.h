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
// uninitialized-callback-field
// (docs/checks/uninitialized-callback-field.md): a function that allocates
// an object with memory nobody cleared and returns it without setting a
// function-pointer member that other code reads.
//
// collect records, per TU:
//   - every object a function allocates, and every pointer parameter, with
//     the function-pointer members set through it and the functions it is
//     handed to;
//   - the members a caller sets on the result of a function;
//   - every read of a function-pointer member.
// analyze follows the hand-overs, and reports the members left unset.
// ============================================================================

void collectCallbackFieldFacts(clang::ASTContext &context, FactWriter &out);
void analyzeCallbackFields(const FactCheckInput &input,
                           std::vector<Diagnostic> &diagnostics);

} // namespace vycor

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
// void-context-type-mismatch
// (docs/checks/void-context-type-mismatch.md): an object handed through a
// void * to a function that casts it to an unrelated type.
//
// collect records, per TU:
//   - the one record type a function casts each void * parameter to, and
//     the parameters it hands on;
//   - the calls that pass a typed pointer as a void *, alone (a direct
//     call) or beside a function (a registration), and the fields a
//     function and its context are stored to together;
//   - what a registrar does with a function and a context it is given:
//     calls one with the other, stores both, or hands both on;
//   - the layout of every record involved: what lives at its address.
// analyze pairs contexts with the parameters that receive them and
// reports the pairs whose types cannot share an address.
// ============================================================================

void collectVoidContextFacts(clang::ASTContext &context, FactWriter &out);
void analyzeVoidContexts(const FactCheckInput &input,
                         std::vector<Diagnostic> &diagnostics);

} // namespace vycor

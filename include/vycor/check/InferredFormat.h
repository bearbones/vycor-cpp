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
// inferred-format-string (docs/checks/inferred-format-string.md): text that
// is not a literal reaching the format parameter of a printf-style wrapper
// that does not carry __attribute__((format)), so no compiler warning sees
// the call.
//
// collect records, per TU:
//   - each function's parameters that reach the format argument of a
//     function known to take one (a printf-family function, or anything
//     declared with the attribute) or a character-pointer argument of
//     another function;
//   - per call of a function without the attribute, where each
//     character-pointer argument comes from.
// analyze infers the wrappers over the whole program (a function that
// passes its parameter on as a format, and its own arguments with it), then
// reports the calls that pass one a non-literal and no arguments.
// ============================================================================

void collectInferredFormatFacts(clang::ASTContext &context, FactWriter &out);
void analyzeInferredFormats(const FactCheckInput &input,
                            std::vector<Diagnostic> &diagnostics);

} // namespace vycor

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

#include <vector>

namespace clang {
class ASTContext;
} // namespace clang

namespace vycor {

struct Diagnostic;
struct FactCheckInput;
class FactWriter;

// ============================================================================
// error-pointer-mismatch: a function reports failure with a null pointer or
// with an error pointer (ERR_PTR, MAP_FAILED), and a caller that tests for
// the other kind only goes on to dereference what it got.
//
// Each TU records what a function's return statements can yield: null, an
// error pointer, or the result of another function, less what the function
// tested for before it returned. For a call's result it records which tests
// come before the first dereference, here or in a function it is passed to.
// The analysis settles what every function can return and joins the two.
// docs/checks/error-pointer-mismatch.md is the user's page.
// ============================================================================

void collectErrorPointerFacts(clang::ASTContext &context, FactWriter &out);

void analyzeErrorPointers(const FactCheckInput &input,
                          std::vector<Diagnostic> &diagnostics);

} // namespace vycor

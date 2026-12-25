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

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/SourceManager.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Allocator.h"

#include <algorithm>
#include <initializer_list>
#include <string>

namespace vycor {

// ============================================================================
// AST reading the fact checks (check/FactCheck.h) share: which functions a
// TU defines, what names a declaration across TUs, and where an
// expression was written.
// ============================================================================

// Names declarations and locations of one TU; every answer is cached.
class FactNames {
public:
  explicit FactNames(clang::ASTContext &context)
      : context_(context), sm_(context.getSourceManager()) {}

  // The identity a declaration has in every TU: its USR. The USR of an
  // internal-linkage one holds only its file's base name: the file is
  // appended, and for a function or variable of a header the main file, as
  // each TU has its own. The file is also appended for a member of a struct
  // a C source file defines, but not for the struct, which other files can
  // declare. "" when it has none. The text lives as long as this does.
  llvm::StringRef key(const clang::Decl *decl);
  // "file:line:col" of the expansion location, the file absolute.
  std::string at(clang::SourceLocation loc) const;
  [[nodiscard]] bool inSystemHeader(clang::SourceLocation loc) const {
    return loc.isInvalid() ||
           sm_.isInSystemHeader(sm_.getExpansionLoc(loc));
  }
  clang::ASTContext &context() const { return context_; }

private:
  clang::ASTContext &context_;
  const clang::SourceManager &sm_;
  // A map that holds the strings themselves would move them as it grows.
  llvm::BumpPtrAllocator text_;
  llvm::DenseMap<const clang::Decl *, llvm::StringRef> keys_;
};

// Whether a function's USR survives edits: one of a lambda's call operator
// or a local class's method is spelled with its location.
bool isStableScope(const clang::FunctionDecl *fn);

// The identity of the scope a finding is in, for Diagnostic::scope: the USR
// of the function or namespace-scope variable, or of the nearest stable
// function around it. Without paths or offsets, unlike FactNames::key: it
// goes into the finding's fingerprint. "" when there is none.
std::string reportScope(const clang::Decl *decl);

// Calls `fn` with every function body the TU holds outside system headers,
// in source order: written functions, the instantiations of templates
// (not the templates), and lambdas' call operators. The instantiations of a
// generic lambda come with the lambda.
void forEachFunctionBody(
    clang::ASTContext &context,
    llvm::function_ref<void(const clang::FunctionDecl *)> fn);

// Calls `fn` with every expression outside system headers that no function
// body holds, and the declaration it belongs to: the initializer of a
// variable at namespace scope or of a static data member, a default member
// initializer, and a default argument (which belongs to its function).
void forEachInitializer(
    clang::ASTContext &context,
    llvm::function_ref<void(const clang::NamedDecl *at,
                            const clang::Expr *init)>
        fn);

// Calls `fn` with every statement and expression of a function (its
// constructor initializers included) before that node's children, in
// source order. A lambda's body is its own function and is not entered;
// its captures are. Default arguments and default member initializers are
// left to forEachInitializer. Unevaluated operands are skipped.
void forEachStmt(const clang::FunctionDecl *function,
                 llvm::function_ref<void(const clang::Stmt *)> fn);
void forEachStmt(const clang::Stmt *root,
                 llvm::function_ref<void(const clang::Stmt *)> fn);

// Whether a name is one of a few.
inline bool isOneOf(llvm::StringRef name,
                    std::initializer_list<llvm::StringRef> names) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

// The declared callee of a call, or nullptr (a call through a pointer).
// Sees through a comma: a macro that records the source position first
// expands to (note(__FILE__, __LINE__), function)(arguments).
const clang::FunctionDecl *calleeOf(const clang::CallExpr *call);

// The arguments, the first of which belongs to the callee's first
// parameter: an operator call lists the object before them.
llvm::ArrayRef<const clang::Expr *>
argumentsOf(const clang::CallExpr *call, const clang::FunctionDecl *callee);

// Calls `fn` with every expression the statement lets be written to:
// assigned, its address taken, or bound to a reference that is not const.
// `assigned` is the value when it is known. p += 1 is no write: it moves
// within what p already points to.
void forEachWrite(const clang::Stmt *stmt,
                  llvm::function_ref<void(const clang::Expr *target,
                                          const clang::Expr *assigned)>
                      fn);

// The variable an expression names, or nullptr.
const clang::VarDecl *variableIn(const clang::Expr *expr);

// Whether a call may run an override of the method it names.
bool isDispatched(const clang::CallExpr *call);

// Whether control does not go on after this statement: a return, a jump, a
// throw, or a call that does not return.
bool isExit(const clang::Stmt *stmt);

// What only runs under a condition in one function body. survey() takes
// every statement in the order forEachStmt visits them, parents first.
class Conditions {
public:
  void clear();
  void survey(const clang::Stmt *stmt);

  // The innermost branch a statement is in; null when it is always reached.
  const clang::Stmt *branchOf(const clang::Stmt *stmt) const {
    return branch_.lookup(stmt);
  }
  // Calls `visit(condition)` for each condition around a statement, with null
  // for a loop or a handler without one.
  void around(const clang::Stmt *stmt,
              llvm::function_ref<void(const clang::Expr *)> visit) const;

  // The conditions that decide whether the function goes on, with where.
  using Test = std::pair<const clang::Expr *, clang::SourceLocation>;
  const std::vector<Test> &tests() const { return tests_; }

private:
  llvm::DenseMap<const clang::Stmt *, const clang::Stmt *> branch_;
  // A branch's condition, and the branch it is in.
  llvm::DenseMap<const clang::Stmt *,
                 std::pair<const clang::Expr *, const clang::Stmt *>>
      why_;
  std::vector<Test> tests_;
};

// Strips parentheses, casts, and the temporaries and cleanups around an
// expression, and takes a statement expression's last one.
const clang::Expr *stripCasts(const clang::Expr *expr);

} // namespace vycor

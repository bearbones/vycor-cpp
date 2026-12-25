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

#include "vycor/callgraph/StringInterner.h"
#include "vycor/check/FactCheck.h"
#include "vycor/check/IsaLeak.h"

#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vycor {

// A single function overload discovered during indexing.
struct FunctionOverloadEntry {
  std::string qualifiedName; // e.g. "MathLib::scale"
  std::string headerPath;   // file where declared
  std::vector<std::string> paramTypes; // e.g. {"MathLib::Vector", "double"}
  std::string returnType;
  unsigned sourceLine = 0;
};

// A single deduction guide discovered during indexing.
struct DeductionGuideEntry {
  std::string templateName;            // e.g. "Container"
  std::string headerPath;             // file where declared
  std::vector<std::string> paramTypes; // e.g. {"const char *"}
  std::string deducedType;            // e.g. "Container<std::string>"
  unsigned sourceLine = 0;
};

// Coverage-relevant properties of a header-defined class member function.
// Used to diagnose why certain inline methods get dummy coverage records
// (hash 0x0) while sibling methods in the same class do not.
struct CoveragePropertyEntry {
  std::string qualifiedName;    // e.g. "MyClass::getValue"
  std::string headerPath;
  unsigned sourceLine = 0;
  std::string enclosingClass;   // qualified name of parent CXXRecordDecl

  // GVA linkage — the primary signal for coverage instrumentation fate.
  // Maps to clang::GVALinkage: 0=Internal, 1=AvailableExternally,
  // 2=DiscardableODR, 3=StrongODR, 4=StrongExternal
  int gvaLinkage = -1;

  bool isInlined = false;
  bool isConstexpr = false;
  bool isDefaulted = false;
  bool isTrivial = false;
  bool isVirtual = false;
  bool isStaticMethod = false;
  bool isImplicitlyInstantiable = false;
  int templatedKind = 0;
  int storageClass = 0;
  int formalLinkage = 0;
  unsigned bodyStmtCount = 0;   // body complexity heuristic
  std::string signature;        // e.g. "int MyClass::getValue() const"
};

// Type relation index: the conservative convertibility model consulted by
// the analyzer's overload scorer. Populated during phase 1 indexing from
// CXXRecordDecl bases, non-explicit converting constructors, and non-explicit
// conversion operators. Keys and values are normalized through
// `normalizeTypeForMatching` so lookup is spelling-insensitive.
//
// Scope and limitations (the scorer documents these again at its call site):
//  - single-hop only: we do not chain A -> B -> C
//  - string-based type identity (no ODR / typedef transparency beyond what
//    the indexer canonicalizes before inserting)
//  - no template deduction
//  - explicit ctors and conversion operators are filtered out by the indexer
//
// This structure is intentionally coarser than Clang Sema. It exists to
// drop candidates that clearly cannot apply and to license candidates that
// are viable via a standard conversion path the analyzer would otherwise
// miss — nothing more.
struct TypeRelationIndex {
  void addBase(const std::string &derived, const std::string &base);
  void addCtorEdge(const std::string &toType, const std::string &fromType);
  void addConvOpEdge(const std::string &fromType, const std::string &toType);

  // Merge another index's edges into this one (parallel shard merge and
  // checkpoint replay). Dedup is the same as the add* methods'.
  void absorb(const TypeRelationIndex &other);

  // Edge enumeration with resolved strings, for checkpoint serialization.
  // Deterministic per index instance (map iteration order), not across
  // instances.
  template <typename Fn> void forEachBase(Fn fn) const {
    for (const auto &kv : bases_)
      for (SId base : kv.second)
        fn(interner_.resolve(kv.first), interner_.resolve(base));
  }
  template <typename Fn> void forEachCtorEdge(Fn fn) const {
    for (const auto &kv : ctorEdges_)
      for (SId from : kv.second)
        fn(interner_.resolve(kv.first), interner_.resolve(from));
  }
  template <typename Fn> void forEachConvOpEdge(Fn fn) const {
    for (const auto &kv : convOpEdges_)
      for (SId to : kv.second)
        fn(interner_.resolve(kv.first), interner_.resolve(to));
  }

  // Transitive base-class check (cycle-safe). Returns true when
  // `derived == maybeBase` or when `maybeBase` appears anywhere on the
  // chain of base classes reachable from `derived`.
  bool isBaseOrSelf(const std::string &derived,
                    const std::string &maybeBase) const;

  // Conservative single-hop convertibility check used by the analyzer. The
  // rules (in order): identity after normalization, both arithmetic builtins,
  // pointer/reference-stripped derived-to-base, a converting constructor
  // edge, a conversion-operator edge. Returns false otherwise.
  bool isConvertible(const std::string &from, const std::string &to) const;

private:
  using SId = StringInterner::Id;
  StringInterner interner_;

  // Guards the edge maps during add*/absorb: the parallel check phase 1
  // writes from several threads. Reads (isBaseOrSelf/isConvertible/forEach*)
  // don't lock — like CallGraph, the phase barrier guarantees writers have
  // quiesced before phase 2 reads begin.
  mutable std::mutex writeMutex_;

  // Normalized derived className -> list of direct base class names.
  std::unordered_map<SId, std::vector<SId>> bases_;

  // Normalized target type -> list of source types accepted by a non-explicit
  // single-argument converting constructor of that target.
  std::unordered_map<SId, std::vector<SId>> ctorEdges_;

  // Normalized source type -> list of target types reachable via a non-explicit
  // conversion operator on the source.
  std::unordered_map<SId, std::vector<SId>> convOpEdges_;
};

// One ODR-relevant definition site: a vague-linkage entity (inline
// function, in-class method body, class definition) whose definitions the
// linker silently merges across TUs WITHOUT comparing content — precisely
// the ODR-violation class ordinary builds never diagnose (duplicate strong
// symbols are a linker error; duplicate weak/COMDAT symbols are "pick
// one"). Collected during phase-1 indexing only when
// AnalysisOptions::enableOdrDiag is set; analyzeOdrViolations compares
// sites and hashes across the whole project.
struct OdrEntry {
  std::string qualifiedName;
  // Full function type spelling (params + cv/ref quals) for functions —
  // distinguishes overloads and const/non-const method pairs. "" for
  // classes.
  std::string signature;
  bool isClass = false;
  std::string enclosingClass; // methods: qualified parent class, else ""
  std::string filePath;       // definition site
  unsigned line = 0;
  uint64_t odrHash = 0;       // clang::ODRHash over the definition
  std::string tuPath;         // representative TU that compiled this variant
};
using OdrDefinitionEntry = OdrEntry;

// One explicit (full) class template specialization discovered during
// indexing. Backs the specialization-visibility check: a TU that
// implicitly instantiates the primary template while an explicit
// specialization exists elsewhere in the program — invisible to that TU —
// is ill-formed, no diagnostic required ([temp.expl.spec]): some TUs use
// the primary's instantiation and some the specialization, and neither
// the compiler (single-TU view) nor the linker (both symbols are vague
// linkage) will ever complain. Always collected — explicit
// specializations are rare enough that indexing them costs nothing.
struct SpecializationEntry {
  std::string templateName; // qualified primary template name, e.g. "std::hash"
  std::string argsString;   // canonical comma-joined template arguments
  std::string headerPath;   // where the specialization is declared
  unsigned line = 0;
  // Brief description of how the explicit specialization resolves (e.g.,
  // "specialization inheriting fmt::ostream_formatter" or
  // "explicit specialization body { ... }").
  std::string resolutionSummary;
};
using TemplateSpecializationEntry = SpecializationEntry;

// One written-out default argument on one function declaration site.
// Default arguments live on DECLARATIONS, and different headers can
// legally carry different ones for the same function — each TU silently
// calls with whatever value its includes provided. Only defaults actually
// written at the site are recorded (redeclarations inheriting a default
// from an earlier declaration in the same TU are skipped), so a
// cross-site conflict means two headers genuinely disagree.
struct DefaultArgEntry {
  std::string qualifiedName;
  std::string signature; // full function type spelling (overload identity)
  unsigned paramIndex = 0;
  std::string paramName;
  std::string defaultText; // source spelling of the default expression
  std::string filePath;
  unsigned line = 0;
};

// One static-initialization root: a static-storage-duration variable
// definition, or an __attribute__((constructor)) function. Dynamic
// initializers run before main() — and, when the library is loaded with
// dlopen (Android System.loadLibrary, plugins), UNDER the dynamic
// linker's global lock, in an order that follows link order. Two checks
// consume these: static-init-order (cross-TU initialization-order
// dependencies) and static-init-hazards (initializers that transitively
// reach the dynamic linker or thread create/join). Function-local statics
// are excluded by construction: they initialize lazily and are safe.
struct StaticInitEntry {
  std::string qualifiedName;
  std::string filePath; // definition site
  unsigned line = 0;
  bool dynamicInit = false;    // initializer runs at load time
  bool isConstructorFn = false; // __attribute__((constructor)) function
  // Externally-visible static-storage globals the initializer expression
  // references directly (static-init-order's dependency edges).
  std::vector<std::string> referencedGlobals;
  // Functions/constructors the initializer expression calls directly —
  // BFS seeds for static-init-hazards' walk over the call graph (global
  // initializer expressions have no enclosing function, so the graph
  // itself has no edges out of them).
  std::vector<std::string> calledFunctions;
  // The same calls as (call-graph USR, qualified name): the exact
  // instantiation or overload called, so the hazard walk does not start
  // from every function sharing the name.
  std::vector<std::pair<std::string, std::string>> calledUsrs;
};

// Name-level per-function call summary, collected during the check parse
// itself (no second frontend pass — this is what lets the transitive
// static-init-order and exception-escape analyses stay out of the
// compute-heavy group). Merged by qualified name across TUs, which
// deliberately conflates overload sets: the consumers over-approximate,
// and their docs say so. Only functions with something to say (a call, a
// global reference, or an uncaught throw) get an entry.
struct FunctionSummaryEntry {
  std::string qualifiedName;
  std::string filePath; // first definition site seen
  unsigned line = 0;
  bool isNoexcept = false;       // cannot throw per its exception spec
  bool hasUncaughtThrow = false; // a throw not inside any try in the body
  std::vector<std::string> calledFunctions; // all direct calls
  // Direct calls NOT lexically inside a try block — the ones an exception
  // would escape through.
  std::vector<std::string> unguardedCalls;
  // Optional (calleeName, "file:line") pairs for unguarded call sites.
  std::vector<std::pair<std::string, std::string>> unguardedCallSites;
  // Optional "file:line" of the first uncaught throw in the body.
  std::string uncaughtThrowSite;
  // Externally-visible static-storage globals the body references.
  std::vector<std::string> referencedGlobals;
};

// One internal-linkage static-storage variable DEFINED IN A HEADER, with
// the set of TUs that materialized it. `static int x;` in a header gives
// every including TU its own private copy: writes in one TU are invisible
// in the others, and the address differs per TU. A single-TU tool can
// only see the pattern; counting tuPaths proves the duplication actually
// happened. Const copies are recorded but treated as benign (identical
// immutable values per TU are the common, harmless case).
struct HeaderStaticEntry {
  std::string name; // qualified spelling (anonymous namespaces included)
  std::string filePath; // the defining header
  unsigned line = 0;
  bool isConst = false;
  std::vector<std::string> tuPaths; // distinct TUs with their own copy
};

// One declaration site's RESOLVED exception specification for one
// function. Stored as the evaluated tri-state outcome (cannot-throw vs
// potentially-throwing; dependent/unevaluated specs are skipped at record
// time), NOT the source spelling — so `noexcept(SOME_MACRO)` evaluating
// differently under different compile flags produces two entries at the
// SAME site, which is exactly the divergence the analysis wants to see.
// noexcept doesn't mangle, so contradictory declarations across TUs
// compile and link clean (IFNDR); the signature field is spec-STRIPPED
// (params + method qualifiers) precisely so the with-noexcept and
// without-noexcept declarations of one function land in the same group.
struct ExceptionSpecEntry {
  std::string qualifiedName;
  std::string signature; // spec-stripped: "(params) quals"
  bool isNoexcept = false;
  std::string filePath;
  unsigned line = 0;
};

// A concrete non-system C++ record layout as computed in one translation unit.
// USR preserves declaration identity; targetAbi keeps different architectures /
// C++ ABIs separate. layout is a canonical list of numeric physical-layout
// facts, not an ODR token hash (pragma pack may change it without changing the
// body).
struct AbiLayoutEntry {
  std::string usr;
  std::string qualifiedName;
  std::string targetAbi;
  std::string filePath;
  unsigned line = 0;
  std::string tuPath;
  std::string layout;
};

// noexcept-candidate: what one function definition contributes to the
// proof that it cannot let an exception out. Exact per function (keyed by
// USR), unlike the name-level FunctionSummaryEntry: a "cannot throw"
// claim must hold for every path, so overloads cannot be conflated and a
// callee nothing is known about has to stay unknown.
struct NoexceptFactEntry {
  enum Flag : uint32_t {
    // The definition's type cannot throw (noexcept, throw(), nothrow
    // attribute, an implicitly noexcept destructor or deallocator).
    DeclaredNothrow = 1u << 0,
    // The definition's type can throw. Both bits on one function mean its
    // sightings disagree; it is then proven by its body like any other.
    DeclaredThrowing = 1u << 1,
    // Its own body refutes it: a throw expression no catch-all encloses,
    // or an operation whose target is not statically known (an indirect
    // or virtually dispatched call, a coroutine, a reference dynamic_cast)
    // or a function it folds in with no visible body.
    MayThrow = 1u << 2,
    // Collected from a TU that parsed with errors: the AST may be missing
    // statements, so nothing is proven through this function.
    Unreliable = 1u << 3,
    Virtual = 1u << 4,
    Move = 1u << 5, // move constructor or move assignment operator
    Swap = 1u << 6, // a function or member named swap
    // Part of the proof but never a finding: extern "C", main, a name
    // spelled by a macro, a written noexcept(false), an explicit
    // instantiation, a replaceable allocation function, a consteval
    // function, a definition in a C translation unit.
    NotReportable = 1u << 7,
    // exception-boundary-escape: a C++ definition with C language linkage
    // compiled with exceptions on, so C code can call it and nothing
    // there expects an exception.
    ExternC = 1u << 8,
    // The TU that compiled the definition had exception handling off (a C
    // TU without -fexceptions, or -fno-exceptions): its frames run no
    // cleanups and are marked as never unwinding. Both bits on one
    // function mean its sightings disagree.
    CompiledWithoutExceptions = 1u << 9,
    CompiledWithExceptions = 1u << 10,
  };
  // exception-boundary-escape: what the body itself (and the bodies folded
  // into it) can raise, without following a call to another fact. "Bare"
  // means no try encloses it; "typed" that every enclosing try has only
  // typed handlers. Anything a catch (...) encloses is not recorded.
  enum Reason : uint8_t {
    ThrowBare = 1u << 0,      // a throw expression in project code
    LibraryThrowBare = 1u << 1, // a throw in a system-header body, or a
                                // call to a standard library throw helper
    ThrowTyped = 1u << 2,     // either kind of throw, under a typed try
    DynamicBare = 1u << 3,    // a virtual or indirect call that may throw
    OtherBare = 1u << 4,      // anything else the walk does not model
    AllocBare = 1u << 5,      // a throwing operator new (std::bad_alloc)
    OpaqueTyped = 1u << 6,    // dynamic or other under a typed try
    AllocTyped = 1u << 7,     // a throwing operator new under a typed try
  };
  // The bits are in order of how much they tell: the lowest set one is
  // the reason a site is reported for. 8 when none is set.
  static constexpr unsigned reasonRank(uint8_t reasons) {
    for (unsigned i = 0; i < 8; ++i)
      if (reasons & (1u << i))
        return i;
    return 8;
  }
  enum CalleeBit : uint8_t {
    // A proof obligation: an unguarded call (direct, or through functions
    // folded into this one) to a function not declared non-throwing.
    Exit = 1u << 0,
    // A call made by this body or by a function folded into it, guarded
    // or not. Ranking only.
    Call = 1u << 1,
    // The TU that recorded the call holds no definition of the callee, so
    // which definition the call reaches is known only if every TU of the
    // build was indexed.
    Elsewhere = 1u << 2,
    // At least one of the Exit calls is enclosed by no try at all. Exit
    // without Bare: every such call is in a try whose handlers are all
    // typed. exception-boundary-escape only.
    Bare = 1u << 3,
    // What a callee recorded without bits is taken to be.
    AllCalleeBits = Exit | Call | Elsewhere | Bare,
  };
  std::string usr;
  std::string qualifiedName;
  std::string filePath;
  unsigned line = 0;
  unsigned column = 0;
  uint32_t flags = 0;
  // Reason bits, and where the most telling one is: "file:line", and the
  // function folded into this one that holds it (empty: its own body).
  uint8_t reasons = 0;
  std::string reasonSite;
  std::string reasonFunction;
  // Sorted by USR, no duplicates; calleeBits is parallel to it.
  std::vector<std::string> callees;
  std::vector<uint8_t> calleeBits;
};

// exception-boundary-escape: a function handed to something that runs it
// where an exception must not arrive — a new thread, or a C function that
// takes a function pointer — found where it is handed over. What the
// function can raise is summarized the way NoexceptFactEntry summarizes a
// definition, so the search can continue through the facts.
struct ExceptionBoundaryEntry {
  enum Kind : uint8_t {
    ThreadEntry = 0, // std::thread, std::jthread, pthread_create, thrd_create
    CCallback = 1,   // a C-linkage function's function-pointer parameter,
                     // or a function-pointer field of a C struct
  };
  uint8_t kind = ThreadEntry;
  // Identity of the boundary function: its fact key when it has one, else
  // its USR (a lambda's call operator, a template instantiation).
  std::string target;
  std::string qualifiedName;
  std::string filePath; // where the boundary function is defined
  unsigned line = 0;
  unsigned column = 0;
  // What it is handed to ("std::thread", "qsort", "S::callback") and
  // where ("file:line:col").
  std::string api;
  std::string apiSite;
  // Fact key of the C function a callback is passed to; empty for a
  // thread or a struct field.
  std::string receiver;
  // As in NoexceptFactEntry. A target with a fact of its own has no
  // reasons and one callee, itself.
  uint8_t reasons = 0;
  std::string reasonSite;
  std::string reasonFunction;
  std::vector<std::string> callees;
  std::vector<uint8_t> calleeBits;
};

// A diagnostic emitted when analysis finds an issue.
struct Diagnostic {
  enum Kind {
    ADL_Fallback,
    ADL_Ambiguity,                // including the missing header would make
                                  // this call an ambiguous overload resolution
    ADL_SameScore,                // an invisible overload ties the resolved
                                  // one on every argument position — inclusion
                                  // order silently decides which wins
    CTAD_Fallback,
    Coverage_GVAMismatch,         // siblings have different GVA linkage
    Coverage_DiscardableODR,      // method has GVA_DiscardableODR (COMDAT risk)
    Coverage_AvailableExternally, // method may be discarded by optimizer
    Coverage_PropertyDivergence,  // siblings diverge on complexity/properties
    DeadCode_Pessimistic,         // function unreachable via proven paths
    DeadCode_Optimistic,          // function reachable only via plausible paths
    ODR_DuplicateDefinition,      // one vague-linkage entity, multiple
                                  // distinct definition sites with differing
                                  // bodies — the linker keeps one arbitrarily
    ODR_DivergentDefinition,      // one definition site whose body hashes
                                  // differently across TUs (preprocessor-
                                  // dependent definition)
    Specialization_Invisible,     // TU instantiates a primary template while
                                  // an explicit specialization exists in a
                                  // header this TU does not include (IFNDR)
    DefaultArg_Divergent,         // declaration sites disagree on a
                                  // parameter's default argument — each TU
                                  // silently calls with a different value
    StaticInit_OrderDependency,   // a dynamic initializer reads another
                                  // TU's dynamically-initialized global —
                                  // cross-TU init order is unspecified
    StaticInit_Hazard,            // a static initializer transitively
                                  // reaches dlopen/dlsym/thread create-join
                                  // — deadlock risk under the loader lock
    Exception_Escape,             // a noexcept function can transitively
                                  // reach an uncaught throw (std::terminate)
    HeaderStatic_Duplicated,      // a mutable static defined in a header is
                                  // materialized by multiple TUs — forked
                                  // per-TU state
    ExceptionSpec_Divergent,      // declaration sites disagree on whether a
                                  // function can throw — callers compile
                                  // contradictory unwind assumptions
    AbiLayout_Divergent,
    Internal_Unreferenced,        // external linkage, no header declaration,
                                  // no reference from another TU
    Internal_DeclaredInHeader,    // declared in a header, but no other TU
                                  // references it
    Internal_TestOnly,            // only test sources in other TUs
                                  // reference it
    Internal_Unproven,            // Internal_Unreferenced from facts that do
                                  // not cover the whole program
    Noexcept_Candidate,           // a function proven unable to throw that
                                  // is not declared noexcept
    Noexcept_CandidateMove,       // the same, for a move constructor or
                                  // move assignment operator
    Noexcept_CandidateVirtual,    // the same, for a virtual function
    IsaLeak_Divergent,            // a vague-linkage function emitted by TUs
                                  // built with different code generation
    IsaLeak_Inlined,              // the same, sensitive to the difference
                                  // only through bodies it can inline
    // unsynchronized-shared-global (check/UnsynchronizedSharedGlobal.h)
    SharedGlobal_Race,            // written and accessed from two threads,
                                  // no common lock, search exhaustive
    SharedGlobal_Unproven,        // the same, from facts or a search that
                                  // do not cover the whole program
    SharedGlobal_Plausible,       // the same, through a plausible edge or
                                  // a std::packaged_task
    SharedGlobal_InitThenPublish, // one side on the main thread: ordering
                                  // before the thread start not proven
    // lock-order-inversion (check/LockOrderInversion.h)
    LockOrder_Inversion,          // locks acquired in opposite orders (or
                                  // one again while held), edges proven
    LockOrder_Unproven,           // the same, from facts or a search that
                                  // do not cover the program
    LockOrder_Plausible,          // the same, through a plausible edge
    LockOrder_Shared,             // the same, an acquisition shared
    Custom,                       // named built-in or org check (see
                                  // checkName). Stays last: records carry
                                  // the raw value and reject anything past it
  };
  Kind kind;
  std::string file;          // source file path (repo-relative when projectRoot is set)
  std::string callLocation;  // file:line:col of the call site
  std::string resolvedDecl;  // what the compiler chose
  std::string betterDecl;    // what the global index found
  std::string missingHeader; // which header to include
  std::string message;       // human-readable diagnostic
  std::string checkName;     // for Kind::Custom: named check identity
  // The identity of the entities involved (qualified names, signatures,
  // USRs) for checks whose resolvedDecl/betterDecl do not carry it. Feeds
  // the finding fingerprint (check/Report.h) and never holds a line
  // number, so the fingerprint survives unrelated edits.
  std::vector<std::string> entities;
  // For a call-site finding (adl-visibility, ctad-visibility): the USR of
  // the function whose body holds the call or declaration (the variable's
  // own USR at namespace scope). Also a fingerprint input, so the same
  // fragile call in two functions is two findings, not a collision.
  std::string scope;
  // Position in the emitting analysis's usefulness order, 1 first (the
  // three noexcept-candidate kinds share one sequence); 0 for a check that
  // does not rank. Ranked findings are reported after the unranked ones,
  // in rank order (check/Report.h). Not a fingerprint input: it moves
  // whenever the code around the finding does.
  unsigned rank = 0;
  // Report at Note severity whatever the check's default (a
  // hot-path-effects finding on a path the profile says never ran). Set
  // only by post-analysis passes in the parent; never journaled.
  bool note = false;
};

// Project-wide database of all function overloads and deduction guides.
class GlobalIndex {
public:
  void addFunctionOverload(FunctionOverloadEntry entry);
  void addDeductionGuide(DeductionGuideEntry entry);

  // Find all overloads for a given qualified function name.
  std::vector<const FunctionOverloadEntry *>
  findOverloads(const std::string &qualifiedName) const;

  // Find all deduction guides for a given template name.
  std::vector<const DeductionGuideEntry *>
  findDeductionGuides(const std::string &templateName) const;

  // Coverage property tracking.
  void addCoverageProperty(CoveragePropertyEntry entry);

  std::vector<const CoveragePropertyEntry *>
  findClassMethods(const std::string &enclosingClass) const;

  std::vector<std::string> allIndexedClasses() const;

  // Type relation index — populated by the indexer, queried by the analyzer.
  const TypeRelationIndex &typeRelations() const { return types_; }
  TypeRelationIndex &mutableTypeRelations() { return types_; }

  // ODR definition-site tracking (see OdrEntry). Identical entries — the
  // common case of N TUs including one unchanged header — dedup at insert.
  void addOdrEntry(const OdrEntry &entry);
  void addAbiLayout(const AbiLayoutEntry &entry);
  // Merges by (usr, definition site): flags are OR-ed, callees unioned
  // with their bits OR-ed — every sighting of a definition constrains the
  // proof. One lock for the whole batch (a TU contributes thousands).
  void addNoexceptFacts(std::vector<NoexceptFactEntry> &&entries);
  void addNoexceptFact(NoexceptFactEntry entry);
  // exception-boundary-escape hand-over sites; identical sightings (one
  // header seen by several TUs) dedup at insert.
  void addExceptionBoundaries(std::vector<ExceptionBoundaryEntry> &&entries);
  // isa-leak facts (check/IsaLeak.h): their own store, own lock.
  IsaLeakFacts &mutableIsaLeakFacts() { return isaLeak_; }
  const IsaLeakFacts &isaLeakFacts() const { return isaLeak_; }
  // The fact checks' facts (check/FactCheck.h): their own store, own lock.
  CheckFactStore &mutableCheckFacts() { return checkFacts_; }
  const CheckFactStore &checkFacts() const { return checkFacts_; }
  const std::vector<OdrEntry> &odrDefinitions() const { return odrEntries_; }

  // Explicit class template specializations (see SpecializationEntry).
  // Identical entries dedup at insert.
  void addSpecialization(const SpecializationEntry &entry);

  // Default-argument declaration sites (see DefaultArgEntry). Identical
  // entries dedup at insert.
  void addDefaultArg(const DefaultArgEntry &entry);

  // Static-initialization roots (see StaticInitEntry). Identical entries
  // (same name + site) dedup at insert.
  void addStaticInit(const StaticInitEntry &entry);

  // Header-defined internal-linkage statics (see HeaderStaticEntry).
  // Entries with the same definition site MERGE: tuPaths union.
  void addHeaderStatic(const HeaderStaticEntry &entry);

  // Resolved exception specs per declaration site (see
  // ExceptionSpecEntry). Identical entries dedup at insert.
  void addExceptionSpec(const ExceptionSpecEntry &entry);

  // Function call summaries (see FunctionSummaryEntry). Entries with the
  // same qualified name MERGE: lists union, flags OR, first site wins.
  void addFunctionSummary(const FunctionSummaryEntry &entry);
  const FunctionSummaryEntry *
  findFunctionSummary(const std::string &name) const;
  // Entry for a given variable name, or nullptr (static-init-order resolves
  // referenced globals through this).
  const StaticInitEntry *findStaticInit(const std::string &name) const;
  std::vector<const SpecializationEntry *>
  findSpecializations(const std::string &templateName) const;

  // Total counts for testing/debugging.
  size_t overloadCount() const;
  size_t guideCount() const;
  size_t coverageEntryCount() const;
  size_t odrEntryCount() const;
  size_t abiLayoutCount() const;
  size_t noexceptFactCount() const;
  size_t exceptionBoundaryCount() const;
  size_t specializationCount() const;
  size_t defaultArgCount() const;
  size_t staticInitCount() const;
  size_t functionSummaryCount() const;
  size_t headerStaticCount() const;
  size_t exceptionSpecCount() const;

  // Merge a per-TU shard into this index (parallel phase-1 merge and
  // checkpoint replay). Entries are appended exactly as if the shard's
  // add* calls had run against this index directly — including the
  // duplicate header declarations multiple TUs both see, matching the
  // historical single-index serial behaviour.
  void absorb(const GlobalIndex &shard);

  // Entry enumeration for checkpoint serialization. Deterministic per index
  // instance (map iteration order), not across instances.
  template <typename Fn> void forEachOverload(Fn fn) const {
    for (const auto &kv : overloads_)
      for (const auto &entry : kv.second)
        fn(entry);
  }
  template <typename Fn> void forEachDeductionGuide(Fn fn) const {
    for (const auto &kv : guides_)
      for (const auto &entry : kv.second)
        fn(entry);
  }
  template <typename Fn> void forEachCoverageProperty(Fn fn) const {
    for (const auto &kv : coverageProps_)
      for (const auto &entry : kv.second)
        fn(entry);
  }
  template <typename Fn> void forEachAbiLayout(Fn fn) const {
    for (const auto &entry : abiLayouts_)
      fn(entry);
  }
  template <typename Fn> void forEachNoexceptFact(Fn fn) const {
    for (const auto &entry : noexceptFacts_)
      fn(entry);
  }
  template <typename Fn> void forEachExceptionBoundary(Fn fn) const {
    for (const auto &entry : exceptionBoundaries_)
      fn(entry);
  }
  template <typename Fn> void forEachOdrEntry(Fn fn) const {
    for (const auto &entry : odrEntries_)
      fn(entry);
  }
  template <typename Fn> void forEachSpecialization(Fn fn) const {
    for (const auto &kv : specializations_)
      for (const auto &entry : kv.second)
        fn(entry);
  }
  template <typename Fn> void forEachDefaultArg(Fn fn) const {
    for (const auto &entry : defaultArgs_)
      fn(entry);
  }
  template <typename Fn> void forEachStaticInit(Fn fn) const {
    for (const auto &entry : staticInits_)
      fn(entry);
  }
  template <typename Fn> void forEachFunctionSummary(Fn fn) const {
    for (const auto &entry : functionSummaries_)
      fn(entry);
  }
  template <typename Fn> void forEachHeaderStatic(Fn fn) const {
    for (const auto &entry : headerStatics_)
      fn(entry);
  }
  template <typename Fn> void forEachExceptionSpec(Fn fn) const {
    for (const auto &entry : exceptionSpecs_)
      fn(entry);
  }

private:
  using SId = StringInterner::Id;
  StringInterner interner_;

  // Guards the entry maps during add*/absorb (parallel check phase 1
  // writes from several threads; the interner has its own lock). Reads
  // don't lock — the phase barrier guarantees writers have quiesced before
  // phase 1.5/2 reads begin (see TypeRelationIndex::writeMutex_).
  mutable std::mutex writeMutex_;

  std::unordered_map<SId, std::vector<FunctionOverloadEntry>> overloads_;
  std::unordered_map<SId, std::vector<DeductionGuideEntry>> guides_;
  std::unordered_map<SId, std::vector<CoveragePropertyEntry>> coverageProps_;
  // Plain values, no interning: entry volume is bounded by non-system
  // vague-linkage definitions and hasn't earned ControlFlowIndex-style
  // compaction (same call ChannelIndex made).
  std::vector<AbiLayoutEntry> abiLayouts_;
  std::unordered_set<std::string> abiLayoutKeys_;
  std::vector<NoexceptFactEntry> noexceptFacts_;
  std::unordered_map<std::string, size_t> noexceptFactByKey_;
  std::vector<ExceptionBoundaryEntry> exceptionBoundaries_;
  std::unordered_map<std::string, size_t> exceptionBoundaryKeys_;
  IsaLeakFacts isaLeak_;
  CheckFactStore checkFacts_;
  std::vector<OdrEntry> odrEntries_;
  std::unordered_map<std::string, size_t> odrByKey_; // full-identity dedup keys
  std::unordered_map<SId, std::vector<SpecializationEntry>> specializations_;
  std::vector<DefaultArgEntry> defaultArgs_;
  std::unordered_set<std::string> defaultArgKeys_;
  // deque-free by-name lookup: indices into staticInits_ (stable; the
  // vector only grows).
  std::vector<StaticInitEntry> staticInits_;
  std::unordered_map<std::string, size_t> staticInitByName_;
  std::unordered_set<std::string> staticInitKeys_;
  std::vector<FunctionSummaryEntry> functionSummaries_;
  std::unordered_map<std::string, size_t> functionSummaryByName_;
  std::vector<HeaderStaticEntry> headerStatics_;
  std::unordered_map<std::string, size_t> headerStaticBySite_; // file|line
  std::vector<ExceptionSpecEntry> exceptionSpecs_;
  std::unordered_set<std::string> exceptionSpecKeys_;
  TypeRelationIndex types_;
};
using GlobalCheckIndex = GlobalIndex;

} // namespace vycor

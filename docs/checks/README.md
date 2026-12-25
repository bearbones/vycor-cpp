# Named checks

Every check analysis is a **named check** with its own documentation page,
selectable through a clang-tidy-style specification. Most compare information
**across translation units**. Some opt-in checks
also inspect source-ordered behavior within each TU; their documentation states
which helper definitions and runtime contracts they can model.

Run `vycor-cpp check --list-checks` for the live table, including organization
checks. For a first run, worker options, and CI examples, see the
[check usage guide](../check-usage.md).

## Selecting checks

Three sources, applied in order (later entries win):

1. **`.vycor-check.json`** — discovered by walking up from the working
   directory (like `.clang-tidy`), or named explicitly with
   `--checks-config <file>`:

   ```json
   { "checks": ["all", "-coverage-properties", "-compute-heavy"] }
   ```

2. **`--checks=<spec>`** on the command line, same syntax, comma-separated:

   ```bash
   vycor-cpp check --build-path build --source ... --checks=all,-dead-code
   ```

3. **Legacy toggle flags** (`--odr-diag`, `--coverage-diag`, `--dead-code`)
   append their check as an enable — existing invocations keep working.

Spec entries: `name` enables, `-name` disables, and group names expand to
their members. Unknown names are a hard error (typo protection). With no
configuration at all, the **default** column below applies, plus every
registered organization check.

## Groups

| Group | Meaning |
|---|---|
| `all` | every known check, built-in and organization |
| `noisy` | checks whose findings often need human triage |
| `compute-heavy` | checks that add indexing or graph-construction cost |

Group labels are selection handles, not behavior; membership below is the
initial seeding and may evolve. Organizations can define their own groups
(`registry.addCheckGroup("myorg-strict", {...})` — see
[docs/EXTENDING.md](../EXTENDING.md)).

## Built-in checks

| Check | Default | Severity | Groups | Summary |
|---|---|---|---|---|
| [adl-visibility](adl-visibility.md) | on | warning | — | Fragile ADL resolutions: an invisible overload would win or tie |
| [ctad-visibility](ctad-visibility.md) | on | warning | — | CTAD deducing differently because a deduction guide is not included |
| [specialization-visibility](specialization-visibility.md) | on | error | — | TU instantiates a primary template whose explicit specialization exists elsewhere (IFNDR) |
| [default-arg-divergence](default-arg-divergence.md) | on | warning | — | Declaration sites that disagree on a parameter's default argument |
| [static-init-order](static-init-order.md) | on | warning | — | Dynamic initializers reading another TU's dynamically-initialized global (SIOF) |
| [header-static-duplication](header-static-duplication.md) | on | warning | — | Mutable header-defined statics materialized by multiple TUs (forked per-TU state) |
| [exception-spec-divergence](exception-spec-divergence.md) | on | error | — | Declaration sites that disagree on whether a function can throw |
| [static-init-hazards](static-init-hazards.md) | off | warning | compute-heavy | Static initializers reaching dlopen/dlsym or thread create/join (loader-lock deadlock risk) |
| [exception-escape](exception-escape.md) | off | note | noisy | noexcept functions that can transitively reach an uncaught throw across TUs |
| [abi-layout-divergence](abi-layout-divergence.md) | off | error | compute-heavy | Computed record layouts disagree across linked TUs with the same target ABI |
| [isa-leak](isa-leak.md) | off | warning | compute-heavy | Vague-linkage functions emitted by TUs built with different code-generation flags (target features, FP semantics, exceptions) |
| [odr-violations](odr-violations.md) | off | error | compute-heavy | Vague-linkage definitions that differ across sites or TUs |
| [coverage-properties](coverage-properties.md) | off | note | noisy | GVA linkage / COMDAT properties that make coverage records vanish |
| [callback-under-lock](callback-under-lock.md) | off | warning | compute-heavy | Application callbacks reached with a live nonrecursive mutex guard |
| [dead-code](dead-code.md) | off | note | compute-heavy | Functions unreachable from the entry points via the call graph |
| [could-be-internal](could-be-internal.md) | off | warning | compute-heavy | External functions and variables no other TU references |
| [noexcept-candidate](noexcept-candidate.md) | off | note | compute-heavy | Functions proven unable to throw across TUs that are not declared noexcept |
| [noexcept-candidate-move](noexcept-candidate.md#the-sub-kinds) | off | note | compute-heavy | The same proof for move constructors and move assignment operators |
| [noexcept-candidate-virtual](noexcept-candidate.md#the-sub-kinds) | off | note | compute-heavy | The same proof for virtual functions (noexcept there constrains every override) |
| [exception-boundary-escape](exception-boundary-escape.md) | off | warning (not proven: note) | noisy | Exceptions that can reach a thread entry, a callback handed to C, an `extern "C"` function, or a frame compiled without exceptions |
| [hot-path-effects](hot-path-effects.md) | off | warning (latent: note) | compute-heavy | Allocation, locks, I/O and throws reachable from hot roots (configured, or from a coverage profile) |
| [unsynchronized-shared-global](unsynchronized-shared-global.md) | off | warning | noisy, compute-heavy | Globals written in one thread and accessed in another with no common lock |
| [lock-order-inversion](lock-order-inversion.md) | off | warning | compute-heavy | Locks acquired in opposite orders on different paths, across TUs (a potential deadlock) |
| [inferred-format-string](inferred-format-string.md) | off | warning (no known caller: note) | — | Non-literal text passed as the format of a printf-style wrapper that has no format attribute, inferred across TUs |
| [void-context-type-mismatch](void-context-type-mismatch.md) | off | warning | — | An object passed through a `void *` to a function in any TU that casts it to an unrelated type |
| [error-pointer-mismatch](error-pointer-mismatch.md) | off | warning | — | A result tested only for null that can be an error pointer (`ERR_PTR`, `MAP_FAILED`), or the reverse, and is then dereferenced |
| [allocator-mismatch](allocator-mismatch.md) | off | warning, note when a TU failed to parse | — | Memory released by a function of another family than allocated it: `malloc` and `delete`, `new[]` and `free`, `vmalloc` and `kfree` |
| [uninitialized-callback-field](uninitialized-callback-field.md) | off | warning, note when a TU failed to parse | — | A function that returns an object from `malloc` without setting a function-pointer member that code in any TU reads |

Severity is the SARIF `level` and what `--fail-on` compares against:
`error` for ill-formed programs (IFNDR, ODR), `warning` for proven
hazards, `note` for leads that need triage. These kinds are notes
whatever their check: `ADL_SameScore` (`--warn-same-score`),
`DeadCode_Optimistic`, `IsaLeak_Inlined`, every could-be-internal kind
but `Internal_Unreferenced`, every unsynchronized-shared-global kind
but `SharedGlobal_Race`, and every lock-order-inversion kind but
`LockOrder_Inversion`. Organization checks are warnings.

## Organization checks

Checks registered from `ext/` (per-TU `Check` or cross-TU
`IndexCheck`) participate in the same selection by their `name()`, default
to enabled, and should ship their own page under the fork's `docs/checks/`.
See [docs/EXTENDING.md](../EXTENDING.md).

They inherit everything below through `name()`: it is the finding's
check name, the fingerprint's check input, and the SARIF rule id (with
no `helpUri`, since the page lives in the fork). A Custom diagnostic
whose check left `checkName` empty is attributed to the check that
emitted it.

## Finding identity

Every finding carries a **fingerprint**, the identity that baselines
(`--baseline`), the JSON report, and SARIF `partialFingerprints`
(`vycorFingerprint/v1`) use. Version 1 is the first 16 hex digits of
xxh3-64 over, NUL-separated:

1. `vycor-finding/v1`;
2. the check name (`adl-visibility`, or an organization check's
   `name()`);
3. the kind (`ADL_Fallback`, `ODR_DuplicateDefinition`, ...);
4. the finding's file relative to the project root (`--project-root`,
   default inferred from the enclosing `.git` root or common source
   prefix), `/`-separated;
5. the identity of the entities involved: the qualified names,
   signatures, or USRs the check records (`Diagnostic::entities`); for
   the ADL, CTAD, coverage, and dead-code checks, the resolved and the
   better declaration and the missing header (relative to the root);
   for a check that records neither, the message with every
   `:<line>[:<col>]` removed and every path under the project root made
   root-relative (organization checks should still set `entities`: a
   path outside the root, or any other text that varies, stays in);
6. for the call-site checks (`adl-visibility`, `ctad-visibility`), the
   enclosing function: the USR of the nearest function around the call
   or declaration that is not a lambda or a local class's method (whose
   USRs carry byte offsets), or of the variable for a namespace-scope
   initializer (`Diagnostic::scope`).

By default, all file paths in finding locations, embedded diagnostic
messages, and TU summaries are formatted relative to the project root.
Pass `--absolute-paths` to emit full absolute filesystem paths in
findings and diagnostic messages instead (fingerprints remain
project-root-relative in both modes).

No line or column number enters, so inserting or deleting unrelated
lines above a finding leaves its fingerprint unchanged; renaming an
entity involved, renaming the enclosing function, or moving the finding
to another file, changes it. Moving the checkout elsewhere does not:
every location is made absolute against its TU's compile directory
(so a relative compile command, `directory: build` with
`file: ../src/x.cpp` as Meson writes it, names the real file) and then
relative to the project root.

A fingerprint names a kind of finding, not one occurrence: the same
fragile call written twice in one function gives two findings with the
same fingerprint, and nothing numbers them by line (a number assigned in
line order would move to a different call whenever a copy is inserted
above). The baseline counts occurrences per fingerprint instead (below).
Exact duplicates (the same header finding reached through several TUs)
are merged into one finding.

## Baselines

`--write-baseline <file>` records the current findings; `--baseline
<file>` then reports only what is new. The file (version 2) holds one
entry per distinct fingerprint with how many findings carried it:

```json
{"version": 2, "tool": "vycor-cpp check", "findings": [
  {"fingerprint": "afd3147461fcb3df", "count": 2,
   "check": "adl-visibility", "file": "src/use.cpp",
   "message": "Fragile ADL resolution: ..."}]}
```

`check`, `file`, and `message` are the first such finding's, for people
reading the file; only `fingerprint` and `count` are matched. Per
fingerprint, when a run has N findings and the baseline count is B,
N − B of them are reported as new (none when N ≤ B) and B − N
occurrences are listed as stale (`staleBaseline`, with a `count`). Which
of N identical findings is reported cannot be known from the fingerprint,
so with `--patch-file` or `--git-base` the ones on changed lines are
reported first (a new copy of a baselined call, added above the old ones,
is reported at its own line and is not filtered out as unchanged), and
otherwise the first in report order.

A version-1 file (one entry per finding, colliding fingerprints suffixed
`-1`, `-2`, ...) is still read: the suffixes are dropped and the entries
counted. Rewrite it with `--write-baseline`; call-site findings now
include their enclosing function, so their fingerprints differ from the
ones a version-1 file recorded.

## Suppressing a finding

A comment on the finding's line, or a comment alone on the line above
it, using either `vycor: ignore[...]` or `vycor-disable-next-line` /
`vycor-disable-line`:

```cpp
// vycor: ignore[adl-visibility]
scale(v, 3.14);
// vycor-disable-next-line exception-escape
void safeApi() noexcept { mid(); }
scale(v, 2.5); // vycor: ignore[adl-visibility, odr-violations]
scale(v, 1.0); // vycor-disable-line adl-visibility
// vycor: ignore[*]
scale(v, 1.5);
```

A trailing `vycor: ignore[...]` comment (code before it on the line,
like the `2.5` call) or `vycor-disable-line` covers its own line only,
never the line after it.

`*` suppresses every check. Suppressed findings are counted in the
summary (`suppressed`) and do not affect the exit code. `-v` lists
suppressions that suppressed nothing, in the analyzed TUs and the files
holding findings. For many historical findings at once, use a baseline
(`--write-baseline` / `--baseline`) instead.

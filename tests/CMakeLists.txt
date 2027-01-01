# Catch2 v3.10+ resolution.
#
# Tries three sources in priority order so organizations with hermetic builds
# can override however suits their toolchain:
#
#   1. A pre-existing Catch2::Catch2WithMain target. A parent project, internal
#      package manager, or CMake toolchain file may create the imported target
#      before this directory is added — we honor it untouched.
#
#   2. find_package(Catch2 3.10 CONFIG). Covers system installs, vcpkg, Conan,
#      Spack, and any layout that ships Catch2's CMake config files. Override
#      the search by setting CMAKE_PREFIX_PATH or Catch2_DIR.
#
#   3. Vendored submodule at extern/Catch2. Default for hands-off builds.
#      Replace the URL in .gitmodules to point at an internal mirror or fork.
#
# We deliberately do NOT use FetchContent: hermetic builds should not require
# network access at configure time, and the source of Catch2 should be a
# decision the caller's environment makes — not ours.

set(_catch2_origin "")

if(NOT TARGET Catch2::Catch2WithMain)
  find_package(Catch2 3.10 QUIET CONFIG)
  if(Catch2_FOUND)
    set(_catch2_origin "package (${Catch2_DIR})")
  endif()
endif()

if(NOT TARGET Catch2::Catch2WithMain)
  set(_catch2_submodule "${CMAKE_SOURCE_DIR}/extern/Catch2")
  if(EXISTS "${_catch2_submodule}/CMakeLists.txt")
    set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
    set(CATCH_INSTALL_EXTRAS ON CACHE BOOL "" FORCE)
    # Explicit binary dir required because the source lives outside this
    # directory (extern/ is a sibling of tests/, not a child).
    add_subdirectory("${_catch2_submodule}" "${CMAKE_BINARY_DIR}/extern/Catch2"
                     EXCLUDE_FROM_ALL)
    list(APPEND CMAKE_MODULE_PATH "${_catch2_submodule}/extras")
    set(_catch2_origin "submodule (extern/Catch2)")
  endif()
endif()

if(NOT TARGET Catch2::Catch2WithMain)
  message(FATAL_ERROR
    "Catch2 (>= 3.10) not found. Provide it via one of:\n"
    "  - find_package: install Catch2 v3.10+ and set CMAKE_PREFIX_PATH if\n"
    "    it lives outside the default search paths\n"
    "  - imported target: a parent project or toolchain may pre-define\n"
    "    Catch2::Catch2WithMain before this directory is configured\n"
    "  - vendored submodule: git submodule update --init extern/Catch2\n"
    "Or disable tests entirely with -DVYCOR_BUILD_TESTS=OFF.")
endif()

message(STATUS "Using Catch2 from ${_catch2_origin}")

# Organization extension slot-in (docs/EXTENDING.md): ext/*.cpp registrars
# are linked into the test binary too (directly, not via vycor_lib — see
# src/CMakeLists.txt for why), and orgs can add their own Catch2 tests as
# ext/tests/*.cpp. NOTE: upstream test_extensions.cpp clears the process-wide
# ExtensionRegistry in the sections that need isolation.
file(GLOB VYCOR_EXT_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/ext/*.cpp")
file(GLOB VYCOR_EXT_TEST_SOURCES CONFIGURE_DEPENDS
     "${CMAKE_SOURCE_DIR}/ext/tests/*.cpp")

add_executable(vycor_tests
  test_matcher_engine.cpp
  test_rules_parser.cpp
  test_transforms.cpp
  test_adl_ctad.cpp
  test_coverage_diag.cpp
  test_could_be_internal.cpp
  test_shared_global.cpp
  test_lock_order.cpp
  test_dead_code.cpp
  test_deferred_edges.cpp
  test_allocation_edges.cpp
  test_compiler_written_edges.cpp
  test_hot_path_effects.cpp
  test_precision_identity.cpp
  test_disambiguation.cpp
  test_control_flow.cpp
  test_path_search.cpp
  test_path_oracle.cpp
  test_reference_index.cpp
  test_emission_facts.cpp
  test_reference_tools.cpp
  test_concurrency_index.cpp
  test_channel_index.cpp
  test_query_tools.cpp
  test_megascope_cli.cpp
  test_result_contract.cpp
  test_answer_bounds.cpp
  test_determinism.cpp
  test_change_impact.cpp
  test_source_selection.cpp
  test_deep_chains.cpp
  test_snapshot.cpp
  test_mapped_control_flow.cpp
  test_input_fingerprint.cpp
  test_worker_pool.cpp
  test_extensions.cpp
  test_check_checkpoint.cpp
  test_write_integrity.cpp
  test_check_odr.cpp
  test_check_abi.cpp
  test_check_isa_leak.cpp
  test_check_facts.cpp
  test_check_noexcept_candidate.cpp
  test_check_exception_boundary.cpp
  test_check_specialization.cpp
  test_check_probe.cpp
  test_check_default_args.cpp
  test_check_static_init.cpp
  test_static_init_facts.cpp
  test_metrics.cpp
  test_check_exception_escape.cpp
  test_check_header_static.cpp
  test_check_exception_spec.cpp
  test_check_set.cpp
  test_crash_containment.cpp
  test_check_report.cpp
  test_callback_under_lock.cpp
  test_tooling_runtime.cpp
  test_utf8_strings.cpp
  test_best_practices_regressions.cpp
  test_dependency_audit.cpp
  ${VYCOR_EXT_SOURCES}
  ${VYCOR_EXT_TEST_SOURCES}
  ${VYCOR_SANITIZER_SOURCES}
)

target_link_libraries(vycor_tests PRIVATE
  vycor_lib
  Catch2::Catch2WithMain
)

target_compile_options(vycor_tests PRIVATE ${VYCOR_WARNING_FLAGS})

target_compile_definitions(vycor_tests PRIVATE
  PROJECT_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  VYCOR_MEGASCOPE_PLUGIN_PATH="$<TARGET_FILE:vycor_megascope_plugin>"
  VYCOR_CPP_BINARY="$<TARGET_FILE:vycor-cpp>"
  VYCOR_DEFAULT_CLANG="${LLVM_TOOLS_BINARY_DIR}/clang++"
)
add_dependencies(vycor_tests vycor_megascope_plugin vycor-cpp)

include(Catch)
# The [crash-guard] tests crash a parse on purpose; under LeakSanitizer the
# frames LLVM's CrashRecoveryContext abandons are reported as leaks, so
# those tests alone run with a suppression for them (see the file), and
# do not print the suppressions they used: with a log_path set (CI), that
# summary would be a report file of its own.
# Tags become ctest labels: the TSan job selects the thread-pool tests by
# tag (ctest -L).
catch_discover_tests(vycor_tests TEST_SPEC "~[crash-guard]" ADD_TAGS_AS_LABELS)
catch_discover_tests(vycor_tests TEST_SPEC "[crash-guard]" ADD_TAGS_AS_LABELS
  TEST_LIST vycor_crash_guard_tests
  PROPERTIES ENVIRONMENT
    "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/sanitizers/lsan-crash-recovery.supp:print_suppressions=0")

# End-to-end CLI output contract: the built binary over examples/deep_chains
# against examples/deep_chains/cli-golden/ (scripts/cli-golden.py; refresh
# with --update after an intentional output change).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME cli_golden
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/cli-golden.py
                   --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(cli_golden PROPERTIES LABELS "cli;golden")
  # Warm-refresh equivalence (scripts/warm-refresh-check.py): after each
  # kind of change a warm start must notice, the refreshed index equals
  # a clean rebuild, in-process and under --isolate-workers.
  add_test(NAME warm_refresh
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/warm-refresh-check.py
                   --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(warm_refresh PROPERTIES LABELS "cli;refresh")
  # Index write integrity (scripts/write-integrity-check.py): a bake that
  # could not run never replaces the index, concurrent writers serialize
  # on <index>.lock, and a damaged section is refused by name.
  add_test(NAME write_integrity
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/write-integrity-check.py
                   --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(write_integrity PROPERTIES LABELS "cli;integrity")
  # Paths and source text that are not UTF-8 (scripts/utf8-paths-check.py,
  # callgraph/Utf8.h): nothing the binary prints aborts llvm::json, and
  # paths that differ in one such byte stay two TUs through a warm refresh.
  add_test(NAME utf8_paths
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/utf8-paths-check.py
                   --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(utf8_paths PROPERTIES LABELS "cli;utf8")
  # The validation corpus (scripts/corpus-run.py, docs/validation.md):
  # every case under corpus/cases/ baked and queried, expectations
  # checked. corpus_selfcheck proves the checks can fail: the corpus
  # under each fault injection must fail in the right category.
  add_test(NAME corpus
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/corpus-run.py
                   --binary $<TARGET_FILE:vycor-cpp> --reps 1)
  set_tests_properties(corpus PROPERTIES LABELS "cli;corpus")
  add_test(NAME corpus_selfcheck
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/corpus-run.py
                   --binary $<TARGET_FILE:vycor-cpp> --reps 1 --self-check)
  set_tests_properties(corpus_selfcheck PROPERTIES LABELS "cli;corpus")
  # Crash/hang containment end to end (scripts/interrupt-check.py): a
  # worker killed by --worker-timeout is recorded `timeout`, and SIGINT /
  # SIGTERM mid-bake leave no worker process and no worker directory.
  add_test(NAME interrupt_cleanup
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/interrupt-check.py
                   --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(interrupt_cleanup PROPERTIES LABELS "cli;containment"
                       TIMEOUT 600)
  # check as a CI gate (scripts/check-gate-check.py): exit codes over a
  # TU that fails to parse, JSON/SARIF (schema-validated against
  # tests/data/sarif-schema-2.1.0.json), byte-identical JSON across
  # --checkpoint and --isolate-workers, fingerprints, baselines,
  # suppressions, and the changed-lines filter.
  add_test(NAME abi_layout_gate
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/abi-layout-check.py"
            --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(abi_layout_gate PROPERTIES LABELS "cli;check" TIMEOUT 300)

  add_test(NAME callback_lock_gate
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/scripts/callback-lock-check.py"
            --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(callback_lock_gate PROPERTIES LABELS "cli;check" TIMEOUT 300)

  add_test(NAME hot_path_cli
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/scripts/hot-path-check.py"
            --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(hot_path_cli PROPERTIES LABELS "cli;check" TIMEOUT 300)

  add_test(NAME check_gate
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_SOURCE_DIR}/scripts/check-gate-check.py
                   --binary $<TARGET_FILE:vycor-cpp>)
  set_tests_properties(check_gate PROPERTIES LABELS "cli;check"
                       TIMEOUT 900)
else()
  message(STATUS "python3 not found: the cli_golden test is not registered")
endif()

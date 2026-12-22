cmake_minimum_required(VERSION 3.21)
project(verySL VERSION 0.9.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(MSVC)
    add_compile_options(/W4 /utf-8)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

option(VSL_RUNTIME_ONLY "Only build the read-only shipping SDK" OFF)
add_library(vsl_xxh3 STATIC
    src/model/src/hal/xxh3_simd.cpp
)
add_library(verySL::vsl_xxh3 ALIAS vsl_xxh3)
target_compile_features(vsl_xxh3 PUBLIC cxx_std_20)
target_include_directories(vsl_xxh3 PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/model/include>
    $<INSTALL_INTERFACE:include>
)

add_library(vsl_runtime STATIC
    src/codec/wire/src/vslb_view.cpp
    src/rules/src/command_view.cpp
    src/runtime/src/mapping.cpp
    src/runtime/src/runtime.cpp)
set_target_properties(vsl_runtime PROPERTIES EXPORT_NAME runtime)
add_library(verySL::runtime ALIAS vsl_runtime)
target_compile_features(vsl_runtime PUBLIC cxx_std_20)
foreach(component IN ITEMS runtime model codec/wire rules)
    target_include_directories(vsl_runtime PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/${component}/include>)
endforeach()
target_include_directories(vsl_runtime PUBLIC $<INSTALL_INTERFACE:include>)
target_link_libraries(vsl_runtime PUBLIC vsl_xxh3)
if(NOT VSL_RUNTIME_ONLY)
# ---------------------------------------------------------------------------
# Support: opt-in perf counters + parallel for_each (no upward dependencies)
# ---------------------------------------------------------------------------
add_library(vsl_support STATIC
    src/support/src/perf.cpp
    src/support/src/parallel.cpp
)
target_include_directories(vsl_support PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/support/include>
    $<INSTALL_INTERFACE:include>
)

# ---------------------------------------------------------------------------
# L0: Core Model & Diff (zero upward dependencies)
# ---------------------------------------------------------------------------
add_library(vsl_model STATIC
    src/model/src/arena.cpp
    src/model/src/hash.cpp
    src/model/src/diff.cpp
    src/model/src/format_version.cpp
    src/model/src/columnar.cpp
    src/model/src/validate.cpp
    src/model/src/merge.cpp
)
target_include_directories(vsl_model PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/model/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_model PUBLIC vsl_xxh3)

# ---------------------------------------------------------------------------
# L1-Text: .vsl Lexer / Parser / Canonical Printer (depends only on L0)
# ---------------------------------------------------------------------------
add_library(vsl_text STATIC
    src/codec/text/src/lexer.cpp
    src/codec/text/src/parser.cpp
    src/codec/text/src/printer.cpp
    src/codec/text/src/hal/scan_simd.cpp
)
target_include_directories(vsl_text PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/codec/text/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_text PUBLIC vsl_model)

# ---------------------------------------------------------------------------
# L1-Wire: .vslb Binary Codec + HASH section (depends only on L0)
# ---------------------------------------------------------------------------
add_library(vsl_wire STATIC
    src/codec/wire/src/vslb.cpp
    src/codec/wire/src/model_view.cpp
    src/codec/wire/src/layout.cpp
)
target_include_directories(vsl_wire PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/codec/wire/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_wire PUBLIC vsl_model vsl_runtime)

# ---------------------------------------------------------------------------
# L1-JSON: generic Model <-> JSON bridge (depends only on L0)
# ---------------------------------------------------------------------------
add_library(vsl_json STATIC
    src/codec/json/src/json.cpp
    src/codec/json/src/model_json.cpp
)
target_include_directories(vsl_json PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/codec/json/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_json PUBLIC vsl_model)

# ---------------------------------------------------------------------------
# Refactor: layered, plugin-extensible structural refactoring (needs L0-L3)
# ---------------------------------------------------------------------------
add_library(vsl_refactor STATIC
    src/refactor/src/refactor.cpp
    src/refactor/src/workspace_resolve.cpp
    src/refactor/src/codemod.cpp
)
target_include_directories(vsl_refactor PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/refactor/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_refactor PUBLIC vsl_sema vsl_profile vsl_model)

# ---------------------------------------------------------------------------
# L2: Profile Bootstrap & Loader (depends only on L0 vsl_model)
# ---------------------------------------------------------------------------
add_library(vsl_profile STATIC
    src/profile/src/bootstrap.cpp
    src/profile/src/loader.cpp
)
target_include_directories(vsl_profile PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/profile/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_profile PUBLIC vsl_model)

# ---------------------------------------------------------------------------
# L3: Resolve, Type/Domain Check, Eval & Neutral Graph (depends on L2 + L0)
# ---------------------------------------------------------------------------
add_library(vsl_sema STATIC
    src/sema/src/sema.cpp
    src/sema/src/uid.cpp
    src/sema/src/abi.cpp
    src/sema/src/resolve.cpp
)
target_include_directories(vsl_sema PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/sema/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_sema PUBLIC vsl_profile vsl_model)

# ---------------------------------------------------------------------------
# L4: Rule Pipeline R1-R4 + Provenance (depends on L3 + L2 + L0)
# ---------------------------------------------------------------------------
add_library(vsl_rules STATIC
    src/rules/src/pipeline.cpp
    src/rules/src/compile_ops.cpp
    src/rules/src/expand_arena.cpp
    src/rules/src/command_stream.cpp
    src/rules/src/aot_bake.cpp
)
target_include_directories(vsl_rules PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/rules/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_rules PUBLIC vsl_sema vsl_profile vsl_wire vsl_model)

# ---------------------------------------------------------------------------
# L5: LSP / Document Session + JSON-RPC Server (depends on L0-L4)
# ---------------------------------------------------------------------------
add_library(vsl_lsp STATIC
    src/tools/lsp/src/session.cpp
    src/tools/lsp/src/server.cpp
    src/tools/lsp/src/cache.cpp
)
target_include_directories(vsl_lsp PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/tools/lsp/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_lsp PUBLIC vsl_refactor vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_model)

# ---------------------------------------------------------------------------
# L5: Host SDK (IExtension, ExtensionHost, IBackendEmitter) — strictly outside L0-L4
# ---------------------------------------------------------------------------
add_library(vsl_host STATIC
    src/host/src/host.cpp
)
target_include_directories(vsl_host PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/host/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_host PUBLIC vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_model)

# ---------------------------------------------------------------------------
# L5: VersionStore V0 (optional; local provider + provider registry)
# ---------------------------------------------------------------------------
add_library(vsl_vcs STATIC
    src/vcs/src/version_store.cpp
    src/vcs/src/temporal.cpp
    src/vcs/src/vfs.cpp
    src/vcs/src/artifact.cpp
)
target_include_directories(vsl_vcs PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/vcs/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_vcs PUBLIC vsl_sema vsl_wire vsl_model)

# ---------------------------------------------------------------------------
# L4: Multi-Layer Composer (SubLayers, VariantSet, Over, compute_sparse_over)
# ---------------------------------------------------------------------------
add_library(vsl_blob INTERFACE)
add_library(verySL::vsl_blob ALIAS vsl_blob)
target_compile_features(vsl_blob INTERFACE cxx_std_20)
target_include_directories(vsl_blob INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/blob/include>
    $<INSTALL_INTERFACE:include>)
add_library(vsl_compose STATIC
    src/compose/src/composer.cpp
    src/compose/src/edit_layer.cpp
)
target_include_directories(vsl_compose PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/compose/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_compose PUBLIC vsl_text vsl_wire vsl_model vsl_blob)

add_library(vsl_bake STATIC src/bake/src/project.cpp src/bake/src/closure.cpp)
target_include_directories(vsl_bake PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/bake/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(vsl_bake PRIVATE vsl_compose vsl_rules vsl_refactor vsl_support vsl_json vsl_vcs)
add_library(verySL::vsl_bake ALIAS vsl_bake)

# ---------------------------------------------------------------------------
# L5: Real-Time Hot-Patch Session (DLT3/DLT8 minimal frames + atomic rollback)
# ---------------------------------------------------------------------------
add_library(vsl_live STATIC
    src/live/src/live_patch.cpp
    src/live/src/frame.cpp
    src/live/src/checkpoint.cpp
    src/live/src/stream.cpp
    src/live/src/sync.cpp
)
target_include_directories(vsl_live PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/live/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_live PUBLIC vsl_compose vsl_wire vsl_model)

add_library(vsl_bind STATIC
    src/bind/src/layout.cpp
    src/bind/src/hal/column_diff_simd.cpp
    src/bind/src/source.cpp
    src/bind/src/sink.cpp
    src/bind/src/bridge.cpp
    src/bind/src/batch.cpp
    src/bind/src/keyed_list.cpp
    src/bind/src/live_bridge.cpp
)
add_library(verySL::vsl_bind ALIAS vsl_bind)
target_include_directories(vsl_bind PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/bind/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_bind PUBLIC vsl_live vsl_compose vsl_model)

option(VSL_BUILD_PREDICTION "Build optional client-side field prediction" OFF)
if(VSL_BUILD_PREDICTION)
    add_library(vsl_prediction STATIC src/prediction/src/predictions.cpp)
    add_library(verySL::vsl_prediction ALIAS vsl_prediction)
    target_include_directories(vsl_prediction PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/prediction/include>
        $<INSTALL_INTERFACE:include>)
    target_link_libraries(vsl_prediction PUBLIC vsl_live)
endif()

# ---------------------------------------------------------------------------
# L5: Stable C ABI (for host embedding / FFI / multi-language native integration)
# ---------------------------------------------------------------------------
set(VSL_C_SOURCES
    src/c_api/src/base.cpp
    src/c_api/src/document.cpp
    src/c_api/src/edit.cpp
    src/c_api/src/builder.cpp
    src/c_api/src/repository.cpp
    src/c_api/src/snapshot.cpp
    src/c_api/src/package.cpp
    src/c_api/src/link.cpp
    src/c_api/src/package_metadata.cpp
    src/c_api/src/schema.cpp
    src/c_api/src/compose.cpp
    src/c_api/src/temporal.cpp
    src/c_api/src/artifact.cpp
    src/c_api/src/artifact_build.cpp
    src/c_api/src/host_live.cpp
    src/c_api/src/providers.cpp
    src/c_api/src/vsl_c.cpp
)
find_package(Threads REQUIRED)
add_library(vsl_offline STATIC src/c_api/src/base.cpp src/c_api/src/document.cpp src/c_api/src/artifact.cpp
    src/c_api/src/host_live.cpp src/c_api/src/schema.cpp)
add_library(verySL::vsl_offline ALIAS vsl_offline)
target_compile_definitions(vsl_offline PRIVATE VSL_OFFLINE_ONLY)
target_include_directories(vsl_offline PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c_api/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_offline PRIVATE vsl_compose vsl_text vsl_wire vsl_model Threads::Threads)
add_library(vsl_c STATIC ${VSL_C_SOURCES})
target_include_directories(vsl_c PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c_api/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_c PRIVATE vsl_vcs vsl_host vsl_compose vsl_live vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_model Threads::Threads)

add_library(vsl_c_shared SHARED ${VSL_C_SOURCES})
target_include_directories(vsl_c_shared PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c_api/include>
    $<INSTALL_INTERFACE:include>
)
target_compile_definitions(vsl_c_shared
    PUBLIC VSL_C_SHARED
    PRIVATE VSL_C_EXPORTS
)
set_target_properties(vsl_c_shared PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    VERSION ${PROJECT_VERSION}
    SOVERSION 1
)
target_link_libraries(vsl_c_shared PRIVATE vsl_vcs vsl_host vsl_compose vsl_live vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_model Threads::Threads)

option(VSL_WITH_LORE "Enable the native local Lore repository provider" OFF)
if(VSL_WITH_LORE)
    find_path(LORE_INCLUDE_DIR lore.h REQUIRED)
    find_library(LORE_LIBRARY NAMES lore REQUIRED)
    foreach(target IN ITEMS vsl_c vsl_c_shared)
        target_sources(${target} PRIVATE src/c_api/src/lore.cpp)
        target_compile_definitions(${target} PRIVATE VSL_WITH_LORE=1)
        target_include_directories(${target} SYSTEM PRIVATE "${LORE_INCLUDE_DIR}")
        target_link_libraries(${target} PRIVATE "$<BUILD_INTERFACE:${LORE_LIBRARY}>" "$<INSTALL_INTERFACE:verySL::LoreSDK>")
    endforeach()
endif()

# ---------------------------------------------------------------------------
# Library aliases & aggregate interface target (identical for add_subdirectory
# and find_package(verySL) consumers)
# ---------------------------------------------------------------------------
add_library(verySL::vsl_model    ALIAS vsl_model)
add_library(verySL::vsl_text     ALIAS vsl_text)
add_library(verySL::vsl_wire     ALIAS vsl_wire)
add_library(verySL::vsl_json     ALIAS vsl_json)
add_library(verySL::vsl_support  ALIAS vsl_support)
add_library(verySL::vsl_profile  ALIAS vsl_profile)
add_library(verySL::vsl_sema     ALIAS vsl_sema)
add_library(verySL::vsl_refactor ALIAS vsl_refactor)
add_library(verySL::vsl_rules    ALIAS vsl_rules)
add_library(verySL::vsl_compose  ALIAS vsl_compose)
add_library(verySL::vsl_live     ALIAS vsl_live)
add_library(verySL::vsl_lsp      ALIAS vsl_lsp)
add_library(verySL::vsl_host     ALIAS vsl_host)
add_library(verySL::vsl_vcs      ALIAS vsl_vcs)
add_library(verySL::vsl_c        ALIAS vsl_c)
add_library(verySL::vsl_c_shared ALIAS vsl_c_shared)

add_library(vsl_core INTERFACE)
set_target_properties(vsl_core PROPERTIES EXPORT_NAME core)
target_link_libraries(vsl_core INTERFACE
    vsl_host vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_json vsl_model vsl_support
)
add_library(verySL::core ALIAS vsl_core)

# ---------------------------------------------------------------------------
# L5: CLI tool
# ---------------------------------------------------------------------------
option(VSL_BUILD_CLI "Build the standalone vsl CLI executable" ${PROJECT_IS_TOP_LEVEL})
if(VSL_BUILD_CLI)
add_executable(vsl src/tools/cli/main.cpp)
target_compile_definitions(vsl PRIVATE VSL_VERSION_STRING="${PROJECT_VERSION}")
target_link_libraries(vsl PRIVATE vsl_bake vsl_compose vsl_refactor vsl_vcs vsl_lsp vsl_host vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_model vsl_support)
endif()

# ---------------------------------------------------------------------------
# Tests (C0 / C1 / C1W conformance)
# ---------------------------------------------------------------------------
option(VSL_BUILD_TESTS "Build verySL test suite and benchmarks" ${PROJECT_IS_TOP_LEVEL})
if(VSL_BUILD_TESTS)
enable_testing()

# A test that passes only proves the code ran, not that the test can fail. This target
# breaks each fix in the patch round-trip path one at a time, rebuilds, and requires the
# suite to report failed checks. It mutates sources and rebuilds, so it runs serially and
# needs a clean src/tests tree; exclude it locally with `ctest -LE mutation`.
option(VSL_MUTATION_CHECKS "Run the mutation check (proves the round-trip tests can fail)" OFF)
add_executable(test_c1w tests/cpp/test_c1w.cpp)
target_link_libraries(test_c1w PRIVATE vsl_text vsl_wire vsl_model)
target_compile_definitions(test_c1w PRIVATE
    VSL_EXAMPLES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/examples"
)
add_test(NAME vsl_c1w_conformance COMMAND test_c1w)

if(VSL_MUTATION_CHECKS)
    add_test(NAME vsl_mutation_check
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/mutate-check.sh
                --build-dir ${CMAKE_BINARY_DIR}
                --test test_patch_invert)
    set_tests_properties(vsl_mutation_check PROPERTIES
        RUN_SERIAL ON
        LABELS mutation
        TIMEOUT 900)
endif()

add_executable(test_profile tests/cpp/test_profile.cpp)
target_link_libraries(test_profile PRIVATE vsl_profile vsl_text vsl_wire vsl_model)
target_compile_definitions(test_profile PRIVATE
    VSL_EXAMPLES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/examples"
)
add_test(NAME vsl_m4_profile COMMAND test_profile)

add_executable(test_sema tests/cpp/test_sema.cpp)
target_link_libraries(test_sema PRIVATE vsl_sema vsl_profile vsl_text vsl_wire vsl_model)
add_test(NAME vsl_m5_m6_sema COMMAND test_sema)

add_executable(test_rules tests/cpp/test_rules.cpp)
target_link_libraries(test_rules PRIVATE vsl_rules vsl_sema vsl_profile vsl_text vsl_model)
add_test(NAME vsl_m7_rules COMMAND test_rules)

add_executable(test_fuzz tests/cpp/test_fuzz.cpp)
target_link_libraries(test_fuzz PRIVATE vsl_text vsl_wire vsl_model)
add_test(NAME vsl_fuzz_10k COMMAND test_fuzz)

add_executable(test_lsp tests/cpp/test_lsp.cpp)
target_link_libraries(test_lsp PRIVATE vsl_lsp)
add_test(NAME vsl_m8_lsp_extensions COMMAND test_lsp)

add_executable(test_host_c5 tests/cpp/test_host_c5.cpp)
target_link_libraries(test_host_c5 PRIVATE vsl_host vsl_lsp)
add_test(NAME vsl_m9_host_c5 COMMAND test_host_c5)

add_executable(test_incremental tests/cpp/test_incremental.cpp)
target_link_libraries(test_incremental PRIVATE vsl_lsp)
add_test(NAME vsl_m10_incremental COMMAND test_incremental)

add_executable(test_lsp_server tests/cpp/test_lsp_server.cpp)
target_link_libraries(test_lsp_server PRIVATE vsl_lsp vsl_host vsl_json)
add_test(NAME vsl_m11_lsp_server_xxh3 COMMAND test_lsp_server)

add_executable(test_c_abi_profiles tests/cpp/test_c_abi_profiles.cpp)
target_link_libraries(test_c_abi_profiles PRIVATE vsl_c vsl_lsp)
target_compile_definitions(test_c_abi_profiles PRIVATE
    VSL_EXAMPLES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/examples"
)
add_test(NAME vsl_m12_c_abi_profiles COMMAND test_c_abi_profiles)

add_test(
    NAME vsl_m13_c_abi_consumer
    COMMAND ${CMAKE_COMMAND}
        "-DBUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}"
        "-DBUILD_CONFIG=$<CONFIG>"
        "-DCONSUMER_SRC=${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer_c_abi"
        "-DCONSUMER_LORE=$<$<BOOL:${VSL_WITH_LORE}>:${LORE_LIBRARY}>"
        "-DCONSUMER_LINK_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
        "-DCONSUMER_TOOLCHAIN=${CMAKE_TOOLCHAIN_FILE}"
        "-DCONSUMER_VCPKG_TRIPLET=${VCPKG_TARGET_TRIPLET}"
        "-DCONSUMER_MSVC_RUNTIME=${CMAKE_MSVC_RUNTIME_LIBRARY}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer_c_abi/run_consumer_test.cmake"
)

add_executable(test_workspace_resolve tests/cpp/test_workspace_resolve.cpp)
target_link_libraries(test_workspace_resolve PRIVATE vsl_refactor vsl_sema vsl_profile vsl_text vsl_model)
add_test(NAME vsl_m27_workspace_resolve COMMAND test_workspace_resolve)

add_executable(test_refactor tests/cpp/test_refactor.cpp)
target_link_libraries(test_refactor PRIVATE vsl_refactor vsl_sema vsl_profile vsl_text vsl_model)
add_test(NAME vsl_m26_refactor COMMAND test_refactor)

add_executable(test_decode_options tests/cpp/test_decode_options.cpp)
target_link_libraries(test_decode_options PRIVATE vsl_wire vsl_text vsl_model)
add_test(NAME vsl_m34_decode_options COMMAND test_decode_options)

add_executable(test_merge tests/cpp/test_merge.cpp)
target_link_libraries(test_merge PRIVATE vsl_wire vsl_text vsl_model)
add_test(NAME vsl_m33_merge COMMAND test_merge)

add_executable(test_validate tests/cpp/test_validate.cpp)
target_link_libraries(test_validate PRIVATE vsl_wire vsl_text vsl_model)
add_test(NAME vsl_m32_validate COMMAND test_validate)

add_executable(test_simd tests/cpp/test_simd.cpp)
target_link_libraries(test_simd PRIVATE vsl_text vsl_model)
add_test(NAME vsl_simd COMMAND test_simd)

add_executable(test_bind tests/cpp/test_bind.cpp)
target_link_libraries(test_bind PRIVATE vsl_bind)
add_test(NAME vsl_bind COMMAND test_bind)

add_executable(test_view_traversal tests/cpp/test_view_traversal.cpp)
target_link_libraries(test_view_traversal PRIVATE vsl_wire vsl_text vsl_model)
add_test(NAME vsl_m31_view_traversal COMMAND test_view_traversal)

add_executable(test_view_safety tests/cpp/test_view_safety.cpp)
target_link_libraries(test_view_safety PRIVATE vsl_wire vsl_text vsl_model)
add_test(NAME vsl_m30_view_safety COMMAND test_view_safety)

add_executable(test_file_table tests/cpp/test_file_table.cpp)
target_link_libraries(test_file_table PRIVATE vsl_wire vsl_text vsl_model)
add_test(NAME vsl_m29_file_table COMMAND test_file_table)

add_executable(test_columnar tests/cpp/test_columnar.cpp)
target_link_libraries(test_columnar PRIVATE vsl_text vsl_model)
add_test(NAME vsl_m25_columnar COMMAND test_columnar)

add_executable(test_storage tests/cpp/test_storage.cpp)
target_link_libraries(test_storage PRIVATE vsl_text vsl_wire)
add_test(NAME vsl_storage COMMAND test_storage)
add_executable(test_layout tests/cpp/test_layout.cpp)
target_link_libraries(test_layout PRIVATE vsl_text vsl_wire)
add_test(NAME vsl_layout COMMAND test_layout)

add_executable(test_artifact tests/cpp/test_artifact.cpp)
target_link_libraries(test_artifact PRIVATE vsl_vcs vsl_sema vsl_text vsl_model)
add_test(NAME vsl_m24_artifact COMMAND test_artifact)

add_executable(test_vfs tests/cpp/test_vfs.cpp)
target_link_libraries(test_vfs PRIVATE vsl_vcs vsl_sema vsl_text vsl_model)
add_test(NAME vsl_m23_vfs COMMAND test_vfs)

add_executable(test_temporal tests/cpp/test_temporal.cpp)
target_link_libraries(test_temporal PRIVATE vsl_vcs vsl_sema vsl_text vsl_model)
add_test(NAME vsl_m22_temporal COMMAND test_temporal)

add_executable(test_json_bridge tests/cpp/test_json_bridge.cpp)
target_link_libraries(test_json_bridge PRIVATE vsl_json vsl_text vsl_wire vsl_model)
add_test(NAME vsl_m21_json_bridge COMMAND test_json_bridge)

add_executable(test_support tests/cpp/test_support.cpp)
target_link_libraries(test_support PRIVATE vsl_support)
add_test(NAME vsl_m20_support COMMAND test_support)

add_executable(test_compile_ops tests/cpp/test_compile_ops.cpp)
target_link_libraries(test_compile_ops PRIVATE vsl_host vsl_rules vsl_sema vsl_profile vsl_text vsl_model)
add_test(NAME vsl_m19_compile_ops COMMAND test_compile_ops)

add_executable(test_abi tests/cpp/test_abi.cpp)
target_link_libraries(test_abi PRIVATE vsl_sema vsl_profile vsl_text vsl_model)
add_test(NAME vsl_m18_abi COMMAND test_abi)

add_executable(test_uid tests/cpp/test_uid.cpp)
target_link_libraries(test_uid PRIVATE vsl_sema vsl_profile vsl_text vsl_model)
add_test(NAME vsl_m17_uid COMMAND test_uid)

add_executable(test_patch_invert tests/cpp/test_patch_invert.cpp)
target_link_libraries(test_patch_invert PRIVATE vsl_text vsl_wire vsl_model)
add_test(NAME vsl_m16_patch_invert COMMAND test_patch_invert)

add_executable(test_format_version tests/cpp/test_format_version.cpp)
target_link_libraries(test_format_version PRIVATE vsl_model)
add_test(NAME vsl_m15_format_version COMMAND test_format_version)

add_executable(test_vcs tests/cpp/test_vcs.cpp)
target_link_libraries(test_vcs PRIVATE vsl_vcs vsl_text vsl_wire vsl_model)
add_test(NAME vsl_m14_vcs COMMAND test_vcs)

add_executable(test_c11_consumer tests/c/test_c11_consumer.c)
set_target_properties(test_c11_consumer PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_link_libraries(test_c11_consumer PRIVATE verySL::vsl_c)
add_test(NAME vsl_c11_view_consumer COMMAND test_c11_consumer)

add_subdirectory(examples/sdk)

add_executable(test_delivery tests/cpp/test_delivery.cpp)
target_link_libraries(test_delivery PRIVATE verySL::vsl_offline)
target_include_directories(test_delivery PRIVATE src/model/include)
add_test(NAME delivery_offline COMMAND test_delivery "${CMAKE_CURRENT_BINARY_DIR}/examples/sdk/settings.vsla")
set_tests_properties(delivery_offline PROPERTIES FIXTURES_REQUIRED sdk_delivery)

foreach(linkage IN ITEMS vsl_c vsl_c_shared vsl_offline)
    set(client test_contract_${linkage})
    add_executable(${client} tests/c/test_contract.c)
    set_target_properties(${client} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_link_libraries(${client} PRIVATE verySL::${linkage})
    if(linkage STREQUAL "vsl_offline")
        target_compile_definitions(${client} PRIVATE TEST_OFFLINE)
    endif()
    add_test(NAME contract_${linkage} COMMAND ${client})
    set(cpp_client test_sdk_${linkage})
    add_executable(${cpp_client} tests/cpp/test_sdk.cpp)
    target_link_libraries(${cpp_client} PRIVATE verySL::${linkage})
    if(linkage STREQUAL "vsl_offline")
        target_compile_definitions(${cpp_client} PRIVATE TEST_OFFLINE)
    endif()
    add_test(NAME sdk_${linkage} COMMAND ${cpp_client})
    add_executable(test_host_tree_${linkage} tests/c/test_host_tree.c)
    set_target_properties(test_host_tree_${linkage} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_link_libraries(test_host_tree_${linkage} PRIVATE verySL::${linkage})
    if(linkage STREQUAL "vsl_offline")
        target_compile_definitions(test_host_tree_${linkage} PRIVATE TEST_OFFLINE)
    endif()
    add_test(NAME host_tree_${linkage} COMMAND test_host_tree_${linkage})
endforeach()

add_executable(test_allocation_contract tests/c/test_allocation.c tests/cpp/fail_allocation.cpp)
set_target_properties(test_allocation_contract PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(test_allocation_contract PRIVATE verySL::vsl_c)
add_test(NAME contract_allocation COMMAND test_allocation_contract)

foreach(linkage IN ITEMS vsl_c vsl_c_shared)
    foreach(module IN ITEMS base document edit repository workspace link package_metadata schema shape named policy compose temporal artifact host_live)
        set(client test_${module}_${linkage})
        add_executable(${client} tests/c/test_${module}.c)
        set_target_properties(${client} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
        target_link_libraries(${client} PRIVATE verySL::${linkage})
        add_test(NAME ${module}_${linkage} COMMAND ${client})
    endforeach()
endforeach()

add_executable(bench_document EXCLUDE_FROM_ALL tests/cpp/bench_document.cpp)
target_link_libraries(bench_document PRIVATE verySL::vsl_c vsl_text vsl_wire)
add_executable(test_offline tests/c/test_offline.c)
add_executable(test_host_offline tests/c/test_host_live.c)
target_link_libraries(test_host_offline PRIVATE verySL::vsl_offline)
set_target_properties(test_host_offline PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
add_test(NAME host_live_offline COMMAND test_host_offline)
find_package(Threads REQUIRED)
add_executable(test_host_generation tests/cpp/test_host_generation.cpp)
target_link_libraries(test_host_generation PRIVATE verySL::vsl_offline Threads::Threads)
add_test(NAME host_live_generation COMMAND test_host_generation)
set_tests_properties(host_live_generation PROPERTIES TIMEOUT 30)
target_link_libraries(test_offline PRIVATE verySL::vsl_offline)
set_target_properties(test_offline PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
add_test(NAME artifact_export COMMAND test_artifact_vsl_c "${CMAKE_CURRENT_BINARY_DIR}/offline.vsla")
set_tests_properties(artifact_export PROPERTIES FIXTURES_SETUP offline_data)
add_test(NAME artifact_offline COMMAND test_offline "${CMAKE_CURRENT_BINARY_DIR}/offline.vsla")
set_tests_properties(artifact_offline PROPERTIES FIXTURES_REQUIRED offline_data)

add_executable(test_document_examples tests/cpp/test_document_examples.cpp)
target_link_libraries(test_document_examples PRIVATE verySL::vsl_c vsl_text vsl_wire)
add_test(NAME document_examples COMMAND test_document_examples "${CMAKE_CURRENT_SOURCE_DIR}/examples")

add_executable(test_repository_builtin tests/cpp/test_repository_builtin.cpp)
target_link_libraries(test_repository_builtin PRIVATE verySL::vsl_c vsl_vcs vsl_text)
add_test(NAME repository_builtin COMMAND test_repository_builtin)
add_executable(test_snapshot tests/cpp/test_snapshot.cpp)
target_link_libraries(test_snapshot PRIVATE verySL::vsl_c vsl_vcs vsl_text vsl_wire)
add_test(NAME snapshot_mixed COMMAND test_snapshot)
add_executable(test_package tests/cpp/test_package.cpp)
target_link_libraries(test_package PRIVATE verySL::vsl_c vsl_vcs vsl_text vsl_wire)
add_test(NAME package_index COMMAND test_package)
set_tests_properties(repository_builtin repository_vsl_c repository_vsl_c_shared PROPERTIES TIMEOUT 30)

option(VSL_TEST_LORE "Run the isolated native Lore memory-store probe" OFF)
if(VSL_WITH_LORE)
    find_package(Threads REQUIRED)
    add_executable(test_lore_provider tests/cpp/test_lore_provider.cpp)
    target_include_directories(test_lore_provider SYSTEM PRIVATE "${LORE_INCLUDE_DIR}")
    target_link_libraries(test_lore_provider PRIVATE verySL::vsl_c_shared "${LORE_LIBRARY}" Threads::Threads)
    add_test(NAME lore_provider COMMAND test_lore_provider)
    set_tests_properties(lore_provider PROPERTIES TIMEOUT 60)
    set(VSL_TEST_LORE_SERVER "" CACHE FILEPATH "Optional loreserver executable for isolated loopback tests")
    if(VSL_TEST_LORE_SERVER)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_executable(test_lore_remote tests/cpp/test_lore_remote.cpp)
        target_include_directories(test_lore_remote SYSTEM PRIVATE "${LORE_INCLUDE_DIR}")
        target_link_libraries(test_lore_remote PRIVATE verySL::vsl_c_shared "${LORE_LIBRARY}")
        add_test(NAME lore_remote COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lore_remote.py" "${VSL_TEST_LORE_SERVER}"
            "$<TARGET_FILE:test_lore_remote>" "$<TARGET_FILE_DIR:vsl_c_shared>")
        set_tests_properties(lore_remote PROPERTIES TIMEOUT 240)
    endif()
endif()
if(VSL_TEST_LORE)
    find_package(Threads REQUIRED)
    find_path(LORE_INCLUDE_DIR lore.h REQUIRED)
    find_library(LORE_LIBRARY NAMES lore REQUIRED)
    add_executable(test_lore_c11 tests/c/test_lore_c11.c)
    set_target_properties(test_lore_c11 PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_include_directories(test_lore_c11 SYSTEM PRIVATE "${LORE_INCLUDE_DIR}")
    target_link_libraries(test_lore_c11 PRIVATE "${LORE_LIBRARY}")
    add_test(NAME lore_c11 COMMAND test_lore_c11)
    add_executable(test_lore_memory tests/cpp/test_lore_memory.cpp)
    target_include_directories(test_lore_memory SYSTEM PRIVATE "${LORE_INCLUDE_DIR}")
    target_link_libraries(test_lore_memory PRIVATE "${LORE_LIBRARY}" Threads::Threads verySL::vsl_c)
    add_test(NAME lore_memory COMMAND test_lore_memory)
    set_tests_properties(lore_c11 lore_memory PROPERTIES TIMEOUT 30)
endif()

add_executable(test_expand_arena tests/cpp/test_expand_arena.cpp)
target_link_libraries(test_expand_arena PRIVATE verySL::core)
add_test(NAME vsl_p2_expand_arena COMMAND test_expand_arena)

add_executable(test_aot_command_stream tests/cpp/test_aot_command_stream.cpp)
target_link_libraries(test_aot_command_stream PRIVATE verySL::core)
add_test(NAME vsl_aot_command_stream COMMAND test_aot_command_stream)

add_executable(test_compose tests/cpp/test_compose.cpp)
target_link_libraries(test_compose PRIVATE verySL::vsl_compose)
add_test(NAME vsl_compose COMMAND test_compose)
add_executable(test_sync tests/cpp/test_sync.cpp)
target_link_libraries(test_sync PRIVATE verySL::vsl_live)
add_test(NAME vsl_sync COMMAND test_sync)
add_executable(test_online_stream tests/cpp/test_online_stream.cpp)
target_link_libraries(test_online_stream PRIVATE verySL::vsl_live)
add_test(NAME vsl_online_stream COMMAND test_online_stream)
add_executable(test_recovery tests/cpp/test_recovery.cpp)
target_link_libraries(test_recovery PRIVATE verySL::vsl_live)
add_test(NAME vsl_recovery COMMAND test_recovery)
add_executable(test_checkpoint_retry tests/cpp/test_checkpoint_retry.cpp)
target_link_libraries(test_checkpoint_retry PRIVATE verySL::vsl_live)
add_test(NAME vsl_checkpoint_retry COMMAND test_checkpoint_retry)
if(VSL_BUILD_PREDICTION)
    add_executable(test_predictions tests/cpp/test_predictions.cpp)
    target_link_libraries(test_predictions PRIVATE verySL::vsl_prediction)
    add_test(NAME vsl_predictions COMMAND test_predictions)
endif()

add_executable(test_live_patch tests/cpp/test_live_patch.cpp)
target_link_libraries(test_live_patch PRIVATE verySL::vsl_live verySL::vsl_text)
add_test(NAME vsl_live_patch COMMAND test_live_patch)

add_executable(test_codemod tests/cpp/test_codemod.cpp)
target_link_libraries(test_codemod PRIVATE verySL::vsl_refactor verySL::vsl_text)
add_test(NAME vsl_codemod COMMAND test_codemod)

if(VSL_BUILD_CLI)
add_executable(test_workspace_disk tests/cpp/test_workspace_disk.cpp)
target_include_directories(test_workspace_disk PRIVATE src/tools/cli src/support/include)
target_compile_features(test_workspace_disk PRIVATE cxx_std_20)
add_test(NAME vsl_workspace_disk COMMAND test_workspace_disk)
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_executable(test_runtime tests/cpp/test_runtime.c)
    target_link_libraries(test_runtime PRIVATE verySL::runtime)
    add_test(NAME vsl_runtime COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_runtime.py" $<TARGET_FILE:vsl> $<TARGET_FILE:test_runtime>)
    add_test(NAME vsl_project_bake COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bake.py" $<TARGET_FILE:vsl>)
    add_test(NAME vsl_cli_workspace COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cli_workspace.py" $<TARGET_FILE:vsl>)
endif()
add_test(NAME vsl_cli_version COMMAND $<TARGET_FILE:vsl> --version)
set_tests_properties(vsl_cli_version PROPERTIES PASS_REGULAR_EXPRESSION "verySL 0\\.9\\.0")
add_test(NAME vsl_cli_bake_aot
    COMMAND $<TARGET_FILE:vsl> bake-aot
        --profile "${CMAKE_CURRENT_SOURCE_DIR}/examples/profiles/flow_graph.vsl"
        --out "${CMAKE_CURRENT_BINARY_DIR}/flow_graph_aot.vslb"
        --cmd-out "${CMAKE_CURRENT_BINARY_DIR}/flow_graph_aot.vslc"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/02-graph.vsl"
)
endif()
endif()  # VSL_BUILD_TESTS

# ---------------------------------------------------------------------------
# Optional Upper-Layer Extensions (strictly outside L0-L5 core)
# ---------------------------------------------------------------------------
option(VSL_BUILD_EXTENSIONS "Build optional upper-layer extensions" ${PROJECT_IS_TOP_LEVEL})
if(VSL_BUILD_EXTENSIONS)
    add_subdirectory(extensions/detail_schema)
    add_subdirectory(ue/VerySL/ue_asset extensions/ue_asset)
endif()

# ---------------------------------------------------------------------------
# Performance benchmark (100k nodes: parse / print / VSLB / VslbView / Merkle diff)
# ---------------------------------------------------------------------------
if(VSL_BUILD_TESTS)
add_executable(bench_pkg_prefix tests/cpp/bench_pkg_prefix.cpp)
target_link_libraries(bench_pkg_prefix PRIVATE vsl_sema vsl_profile vsl_text vsl_model)

add_executable(bench_path_lookup tests/cpp/bench_path_lookup.cpp)

add_executable(bench_rules tests/cpp/bench_rules.cpp)
target_link_libraries(bench_rules PRIVATE vsl_rules vsl_sema vsl_profile vsl_text vsl_model)

add_executable(bench_vsl tests/cpp/bench_vsl.cpp)
target_link_libraries(bench_vsl PRIVATE vsl_text vsl_wire vsl_model)
add_executable(bench_address tests/cpp/bench_address.cpp)
target_link_libraries(bench_address PRIVATE vsl_text vsl_wire vsl_model)
add_executable(bench_arena tests/cpp/bench_arena.cpp)
target_link_libraries(bench_arena PRIVATE vsl_text vsl_wire vsl_model vsl_sema)
add_executable(test_address tests/cpp/test_address.cpp)
target_link_libraries(test_address PRIVATE vsl_text vsl_wire vsl_json vsl_model)
add_test(NAME vsl_address COMMAND test_address)
add_executable(bench_memory tests/cpp/bench_memory.cpp)
target_link_libraries(bench_memory PRIVATE vsl_text vsl_wire)
add_executable(bench_sparse tests/cpp/bench_sparse.cpp)
target_link_libraries(bench_sparse PRIVATE verySL::vsl_compose)
add_executable(bench_sync tests/cpp/bench_sync.cpp)
target_link_libraries(bench_sync PRIVATE verySL::vsl_live)

add_executable(bench_lsp tests/cpp/bench_lsp.cpp)
target_link_libraries(bench_lsp PRIVATE vsl_lsp)
endif()  # VSL_BUILD_TESTS

# ---------------------------------------------------------------------------
# Install / find_package(verySL) export
# ---------------------------------------------------------------------------
endif() # NOT VSL_RUNTIME_ONLY
option(VSL_INSTALL "Generate install rules for verySL" ${PROJECT_IS_TOP_LEVEL})
include(GNUInstallDirs)
set(VSL_PACKAGE_SQLITE OFF)
if(NOT VSL_RUNTIME_ONLY)
    option(VSL_BUILD_LIVE_C "Build the portable live replication C API" OFF)
    option(VSL_BUILD_WINDOW "Build ordered collection windows" OFF)
    option(VSL_BUILD_STORAGE "Build durable replication with SQLite" OFF)
    option(VSL_BUILD_BLOB_STORE "Build immutable file segments" ${VSL_BUILD_STORAGE})
    if(VSL_BUILD_BLOB_STORE)
        add_subdirectory(src/blob_store)
    endif()
    if(VSL_BUILD_LIVE_C)
        add_subdirectory(src/live_c)
    endif()
    if(VSL_BUILD_WINDOW)
        add_subdirectory(src/window)
    endif()
    if(VSL_BUILD_STORAGE)
        find_package(SQLite3 REQUIRED)
        if(NOT TARGET SQLite3::SQLite3)
            add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
        endif()
        set(VSL_PACKAGE_SQLITE ON)
        add_subdirectory(src/storage)
        if(VSL_BUILD_LIVE_C)
            add_subdirectory(src/storage_c)
        endif()
        if(VSL_BUILD_WINDOW)
            add_subdirectory(src/window_cache)
        endif()
        if(VSL_BUILD_TESTS)
            add_executable(test_journal_faults tests/cpp/test_journal_faults.cpp)
            target_link_libraries(test_journal_faults PRIVATE vsl_storage SQLite3::SQLite3)
            add_test(NAME vsl_journal_faults COMMAND test_journal_faults)
            add_executable(test_projections tests/online_sdk/projection.cpp)
            target_link_libraries(test_projections PRIVATE vsl_storage vsl_text)
            add_test(NAME vsl_projections COMMAND test_projections)
            find_package(Threads REQUIRED)
            add_executable(test_store_concurrency tests/cpp/test_store_concurrency.cpp)
            target_link_libraries(test_store_concurrency PRIVATE vsl_storage Threads::Threads)
            add_test(NAME vsl_store_concurrency COMMAND test_store_concurrency)
            add_executable(test_online_soak tests/cpp/test_online_soak.cpp)
            target_link_libraries(test_online_soak PRIVATE vsl_storage)
            add_test(NAME vsl_online_soak COMMAND test_online_soak)
            option(VSL_LONG_TESTS "Run extended online replication stress tests" OFF)
            if(VSL_LONG_TESTS)
                add_test(NAME vsl_online_soak_long COMMAND test_online_soak 10000)
                set_tests_properties(vsl_online_soak_long PROPERTIES LABELS stress TIMEOUT 1800)
            endif()
            if(VSL_BUILD_WINDOW)
                add_executable(bench_online tests/cpp/bench_online.cpp)
                target_link_libraries(bench_online PRIVATE vsl_window vsl_storage vsl_live)
            endif()
        endif()
    endif()
    if(VSL_BUILD_WINDOW AND VSL_BUILD_LIVE_C)
        add_subdirectory(src/window_c)
    endif()
    if(VSL_BUILD_PREDICTION AND VSL_BUILD_LIVE_C)
        add_subdirectory(src/prediction_c)
    endif()
    if(VSL_BUILD_LIVE_C)
        add_subdirectory(src/blob_c)
    endif()
    if(VSL_BUILD_TESTS)
        function(vsl_blob_test name dependency)
            if(TARGET ${dependency})
                add_executable(test_${name} tests/cpp/test_${name}.cpp)
                target_link_libraries(test_${name} PRIVATE ${dependency} ${ARGN})
                add_test(NAME vsl_${name} COMMAND test_${name})
            endif()
        endfunction()
        vsl_blob_test(blob vsl_blob)
        vsl_blob_test(blob_live vsl_live)
        vsl_blob_test(blob_window vsl_window)
        vsl_blob_test(blob_cache vsl_window_cache SQLite3::SQLite3)
        if(TARGET vsl_blob_store)
            vsl_blob_test(blob_persistent vsl_storage vsl_blob_store SQLite3::SQLite3)
            vsl_blob_test(blob_stream vsl_window vsl_blob_store)
            if(TARGET vsl_storage AND TARGET vsl_window_cache)
                vsl_blob_test(blob_layers vsl_window_cache vsl_storage vsl_blob_store)
            endif()
            if(UNIX AND TARGET test_blob_persistent)
                add_test(NAME vsl_blob_persistent_low_fd COMMAND /bin/sh -c
                    "ulimit -n 48 && exec \"$1\" --many-segments" sh "$<TARGET_FILE:test_blob_persistent>")
            endif()
        endif()
    endif()
endif()
if(VSL_INSTALL)
include(CMakePackageConfigHelpers)

install(TARGETS vsl_xxh3 vsl_runtime EXPORT verySLTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY src/runtime/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
if(VSL_RUNTIME_ONLY)
    install(DIRECTORY src/model/include/ src/codec/wire/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(FILES src/rules/include/vsl/rules/command_view.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vsl/rules)
else()

install(TARGETS
    vsl_model vsl_text vsl_wire vsl_json vsl_support vsl_profile vsl_sema vsl_refactor
    vsl_rules vsl_bake vsl_blob vsl_compose vsl_live vsl_bind vsl_lsp vsl_host vsl_vcs vsl_c vsl_c_shared vsl_offline vsl_core
    EXPORT verySLTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
if(VSL_BUILD_PREDICTION)
    install(TARGETS vsl_prediction EXPORT verySLTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY src/prediction/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
if(VSL_BUILD_CLI)
install(TARGETS vsl
    EXPORT verySLTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
endif()

install(DIRECTORY
    src/model/include/
    src/codec/text/include/
    src/codec/wire/include/
    src/codec/json/include/
    src/support/include/
    src/profile/include/
    src/sema/include/
    src/refactor/include/
    src/rules/include/
    src/bake/include/
    src/blob/include/
    src/compose/include/
    src/live/include/
    src/bind/include/
    src/tools/lsp/include/
    src/host/include/
    src/vcs/include/
    src/c_api/include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

endif()
install(EXPORT verySLTargets
    FILE verySLTargets.cmake
    NAMESPACE verySL::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/verySL
)

set(VSL_PACKAGE_THREADS OFF)
if(TARGET vsl_window OR TARGET vsl_offline OR TARGET vsl_c)
    set(VSL_PACKAGE_THREADS ON)
endif()
set(VSL_PACKAGE_LORE OFF)
if(VSL_WITH_LORE AND NOT VSL_RUNTIME_ONLY)
    set(VSL_PACKAGE_LORE ON)
endif()
configure_package_config_file(
    cmake/verySLConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/verySLConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/verySL
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/verySLConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/verySLConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/verySLConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/verySL
)
endif()  # VSL_INSTALL

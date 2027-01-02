cmake_minimum_required(VERSION 3.20)
project(synapse_mcp VERSION 0.7.0 LANGUAGES CXX)

include(GNUInstallDirs)

# Optional air-gapped/offline dependency sources (never bypasses ADR-003/ADR-004 verification).
set(SYNAPSE_OFFLINE_DEPS_DIR "" CACHE PATH
    "Optional offline root directory containing local mirrors/bundles for Synapse dependencies")
set(SYNAPSE_JSONCONS_LOCAL_SOURCE "" CACHE PATH
    "Optional local Git repo, bare mirror, or .bundle for pinned jsoncons v1.10.0")
set(SYNAPSE_SRELL_LOCAL_SOURCE "" CACHE PATH
    "Optional local Git repo, bare mirror, or .bundle for pinned SRELL 2026.07")
set(SYNAPSE_CATCH2_LOCAL_SOURCE "" CACHE PATH
    "Optional local archive or directory for Catch2 when tests are enabled")
set(SYNAPSE_SCHEMA_TEST_SUITE_LOCAL_SOURCE "" CACHE PATH
    "Optional local Git repo, bare mirror, or .bundle for pinned JSON Schema Test Suite")

# The checked-in 3.11.3 headers are the one nlohmann/json source for the SDK.
# Do not combine them with an unrelated parent target's include paths.
set(_synapse_json_include "${CMAKE_CURRENT_SOURCE_DIR}/include")
foreach(_json_target IN ITEMS nlohmann_json nlohmann_json::nlohmann_json)
    if(TARGET "${_json_target}")
        get_target_property(_json_source "${_json_target}" SYNAPSE_NLOHMANN_JSON_INCLUDE_DIR)
        if(NOT _json_source STREQUAL _synapse_json_include)
            message(FATAL_ERROR "Pre-existing nlohmann/json target is incompatible with Synapse's vendored 3.11.3 source")
        endif()
    endif()
endforeach()
if(NOT TARGET nlohmann_json::nlohmann_json)
    add_library(synapse_nlohmann_json INTERFACE)
    add_library(nlohmann_json::nlohmann_json ALIAS synapse_nlohmann_json)
    set_target_properties(synapse_nlohmann_json PROPERTIES EXPORT_NAME nlohmann_json)
    target_include_directories(synapse_nlohmann_json INTERFACE
        $<BUILD_INTERFACE:${_synapse_json_include}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    set_property(TARGET synapse_nlohmann_json PROPERTY
        SYNAPSE_NLOHMANN_JSON_INCLUDE_DIR "${_synapse_json_include}")
endif()

include(cmake/JsonconsDependency.cmake)
synapse_add_jsoncons_dependency()

# Define synapse-mcp as an interface (header-only) library
add_library(synapse_mcp INTERFACE)
add_library(synapse::mcp ALIAS synapse_mcp)
set_target_properties(synapse_mcp PROPERTIES EXPORT_NAME mcp)
target_compile_features(synapse_mcp INTERFACE cxx_std_23)

target_include_directories(synapse_mcp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

find_package(Threads REQUIRED)
target_link_libraries(synapse_mcp INTERFACE
    nlohmann_json::nlohmann_json jsoncons::jsoncons Threads::Threads)

set(_synapse_top_level OFF)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(_synapse_top_level ON)
endif()

# Install & CMake package config
option(SYNAPSE_MCP_INSTALL "Generate CMake install targets for Synapse MCP" "${_synapse_top_level}")
if(SYNAPSE_MCP_INSTALL)
    include(CMakePackageConfigHelpers)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/ThirdPartyNotices.cmake")

    get_target_property(_synapse_jsoncons_source jsoncons SYNAPSE_JSONCONS_SOURCE_DIR)
    get_target_property(_synapse_srell_source synapse_srell SYNAPSE_SRELL_SOURCE_DIR)
    set(_synapse_notices_dir "${CMAKE_CURRENT_BINARY_DIR}/notices")
    synapse_generate_third_party_notices(
        SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
        JSONCONS_SOURCE_DIR "${_synapse_jsoncons_source}"
        SRELL_SOURCE_DIR "${_synapse_srell_source}"
        OUTPUT_DIR "${_synapse_notices_dir}"
        OUT_FILES_VAR _synapse_notice_files
    )

    set(_synapse_cmake_install_dir "${CMAKE_INSTALL_DATADIR}/cmake/synapse_mcp")
    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/synapse_mcpConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/synapse_mcpConfig.cmake"
        INSTALL_DESTINATION "${_synapse_cmake_install_dir}"
    )
    # 0.x SemVer: minor versions may introduce documented breaking changes (ADR-005).
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/synapse_mcpConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMinorVersion
        ARCH_INDEPENDENT
    )

    install(TARGETS synapse_mcp synapse_nlohmann_json jsoncons synapse_srell
        EXPORT synapse_mcpTargets)
    install(EXPORT synapse_mcpTargets
        FILE synapse_mcpTargets.cmake
        NAMESPACE synapse::
        DESTINATION "${_synapse_cmake_install_dir}")
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/synapse_mcpConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/synapse_mcpConfigVersion.cmake"
        DESTINATION "${_synapse_cmake_install_dir}")

    # Install supported public headers only; strictly exclude deprecated experimental v0.2 headers.
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/synapse/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/synapse"
        FILES_MATCHING
        PATTERN "*.hpp"
        REGEX "(^|/)include/synapse/(client|process_transport|sse_transport)\\.hpp$" EXCLUDE)

    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/nlohmann/json.hpp"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/nlohmann")

    install(DIRECTORY "${_synapse_jsoncons_source}/include/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/synapse_deps/jsoncons")

    install(FILES
        "${_synapse_srell_source}/srell-src/srell.hpp"
        "${_synapse_srell_source}/srell-src/srell_ucfdata2.h"
        "${_synapse_srell_source}/srell-src/srell_updata3.h"
        "${_synapse_srell_source}/srell-src/license.txt"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/synapse_deps/srell")

    install(FILES ${_synapse_notice_files}
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/synapse_mcp")
endif()

# Benchmarks
option(SYNAPSE_MCP_BUILD_BENCHMARKS "Build Synapse MCP benchmarks" OFF)
if(SYNAPSE_MCP_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

# Examples
option(SYNAPSE_MCP_BUILD_EXAMPLES "Build Synapse MCP examples" "${_synapse_top_level}")
if(SYNAPSE_MCP_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

option(SYNAPSE_MCP_BUILD_INTEROP_TESTS "Build official client interoperability tests" OFF)
option(SYNAPSE_MCP_BUILD_FUZZERS "Build libFuzzer targets (requires Clang)" OFF)
# Tests
option(SYNAPSE_MCP_BUILD_TESTS "Build Synapse MCP tests" "${_synapse_top_level}")
if(SYNAPSE_MCP_BUILD_INTEROP_TESTS AND NOT SYNAPSE_MCP_BUILD_TESTS)
    message(FATAL_ERROR "Interop tests require SYNAPSE_MCP_BUILD_TESTS=ON")
endif()
if(SYNAPSE_MCP_BUILD_FUZZERS AND NOT SYNAPSE_MCP_BUILD_TESTS)
    message(FATAL_ERROR "Fuzzer targets require SYNAPSE_MCP_BUILD_TESTS=ON")
endif()
if(SYNAPSE_MCP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

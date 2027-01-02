cmake_minimum_required(VERSION 3.20)

set(_synapse_bench_repo_root "${CMAKE_CURRENT_SOURCE_DIR}/..")
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(synapse_mcp_benchmarks LANGUAGES CXX)
    # Standalone builds reuse parent dependency resolution (including
    # SYNAPSE_OFFLINE_DEPS_DIR, SYNAPSE_JSONCONS_LOCAL_SOURCE,
    # SYNAPSE_SRELL_LOCAL_SOURCE, or FetchContent) without pulling tests/examples.
    set(SYNAPSE_MCP_INSTALL OFF CACHE BOOL "Generate CMake install targets for Synapse MCP")
    set(SYNAPSE_MCP_BUILD_EXAMPLES OFF CACHE BOOL "Build Synapse MCP examples")
    set(SYNAPSE_MCP_BUILD_TESTS OFF CACHE BOOL "Build Synapse MCP tests")
    add_subdirectory("${_synapse_bench_repo_root}" "${CMAKE_CURRENT_BINARY_DIR}/synapse_mcp")
endif()

if(PROJECT_NAME STREQUAL "synapse_mcp" AND DEFINED PROJECT_VERSION_MINOR)
    set(_synapse_bench_version_minor "${PROJECT_VERSION_MINOR}")
else()
    file(STRINGS "${_synapse_bench_repo_root}/CMakeLists.txt" _synapse_project_line
        REGEX "project\\(synapse_mcp[ \t]+VERSION[ \t]+[0-9]+\\.[0-9]+\\.[0-9]+")
    if(_synapse_project_line MATCHES "VERSION[ \t]+([0-9]+)\\.([0-9]+)\\.([0-9]+)")
        set(_synapse_bench_version_minor "${CMAKE_MATCH_2}")
    else()
        set(_synapse_bench_version_minor 0)
    endif()
endif()

add_executable(synapse_bench synapse_bench.cpp)
target_link_libraries(synapse_bench PRIVATE synapse::mcp)
target_compile_features(synapse_bench PRIVATE cxx_std_23)
target_compile_definitions(synapse_bench PRIVATE
    SYNAPSE_MCP_VERSION_MINOR=${_synapse_bench_version_minor})

if(MSVC)
    target_compile_options(synapse_bench PRIVATE /W4 /WX)
else()
    target_compile_options(synapse_bench PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

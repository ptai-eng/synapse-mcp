# Honest C++23 capability probe for AppleClang / macOS (and any C++23 toolchain).
# Compiles and executes independent probes for:
#   - <expected>   (std::expected, std::unexpected, monadic operations)
#   - <stop_token> (std::stop_source, std::stop_token, std::stop_callback)
#
# Usage:
#   cmake -P cmake/ProbeAppleClangCpp23.cmake
# Optional -D variables:
#   SYNAPSE_PROBE_BINARY_DIR       Working directory (defaults to a temporary directory)
#   SYNAPSE_PROBE_KEEP_DIR         ON to preserve temporary working directory
#   SYNAPSE_PROBE_GENERATOR        CMake generator override
#   SYNAPSE_PROBE_CXX_COMPILER     C++ compiler override
#   SYNAPSE_PROBE_CXX_FLAGS        Extra C++ compiler flags
#   SYNAPSE_PROBE_CONFIG           Build configuration (default: Release)
#   SYNAPSE_PROBE_OUTPUT_JSON      Optional path to write structured JSON probe evidence
#   SYNAPSE_PROBE_ALLOW_UNSUPPORTED ON to exit 0 even when probe reports UNSUPPORTED
cmake_minimum_required(VERSION 3.20)

set(_cleanup_temp OFF)
if(DEFINED SYNAPSE_PROBE_BINARY_DIR AND NOT "${SYNAPSE_PROBE_BINARY_DIR}" STREQUAL "")
    get_filename_component(_probe_root "${SYNAPSE_PROBE_BINARY_DIR}" ABSOLUTE)
else()
    string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef _probe_id)
    set(_tmp_base "$ENV{TMPDIR}")
    if(_tmp_base STREQUAL "")
        set(_tmp_base "$ENV{TEMP}")
    endif()
    if(_tmp_base STREQUAL "")
        set(_tmp_base "/tmp")
    endif()
    get_filename_component(_probe_root "${_tmp_base}/synapse-cpp23-probe-${_probe_id}" ABSOLUTE)
    if(NOT SYNAPSE_PROBE_KEEP_DIR)
        set(_cleanup_temp ON)
    endif()
endif()

set(_probe_src "${_probe_root}/src")
set(_probe_bld "${_probe_root}/build")
set(_probe_config "Release")
if(DEFINED SYNAPSE_PROBE_CONFIG AND NOT "${SYNAPSE_PROBE_CONFIG}" STREQUAL "")
    set(_probe_config "${SYNAPSE_PROBE_CONFIG}")
endif()

file(MAKE_DIRECTORY "${_probe_src}" "${_probe_bld}")

file(WRITE "${_probe_src}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.20)
project(synapse_cpp23_probe LANGUAGES CXX)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/probe_meta.cmake"
"set(PROBE_COMPILER_ID \"${CMAKE_CXX_COMPILER_ID}\")
set(PROBE_COMPILER_VERSION \"${CMAKE_CXX_COMPILER_VERSION}\")
set(PROBE_COMPILER_PATH \"${CMAKE_CXX_COMPILER}\")
set(PROBE_SYSTEM_NAME \"${CMAKE_SYSTEM_NAME}\")
set(PROBE_SYSTEM_VERSION \"${CMAKE_SYSTEM_VERSION}\")
")

add_executable(probe_env probe_env.cpp)
target_compile_features(probe_env PRIVATE cxx_std_23)
set_target_properties(probe_env PROPERTIES CXX_EXTENSIONS OFF)

add_executable(probe_expected probe_expected.cpp)
target_compile_features(probe_expected PRIVATE cxx_std_23)
set_target_properties(probe_expected PROPERTIES CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
add_executable(probe_stop_token probe_stop_token.cpp)
target_compile_features(probe_stop_token PRIVATE cxx_std_23)
set_target_properties(probe_stop_token PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(probe_stop_token PRIVATE Threads::Threads)

file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/probe_paths-$<CONFIG>.cmake" CONTENT
"set(PROBE_ENV_EXE \"$<TARGET_FILE:probe_env>\")
set(PROBE_EXPECTED_EXE \"$<TARGET_FILE:probe_expected>\")
set(PROBE_STOP_TOKEN_EXE \"$<TARGET_FILE:probe_stop_token>\")
")
]=])

file(WRITE "${_probe_src}/probe_env.cpp" [=[
#include <iostream>
#include <version>
int main() {
#if defined(_LIBCPP_VERSION)
    std::cout << "libc++ " << _LIBCPP_VERSION << '\n';
#elif defined(__GLIBCXX__)
    std::cout << "libstdc++ " << __GLIBCXX__ << '\n';
#elif defined(_MSVC_STL_UPDATE)
    std::cout << "msvc-stl " << _MSVC_STL_UPDATE << '\n';
#else
    std::cout << "unknown\n";
#endif
    return 0;
}
]=])

file(WRITE "${_probe_src}/probe_expected.cpp" [=[
#include <expected>
#include <string>

static std::expected<int, std::string> parse_positive(int v) {
    if (v <= 0) {
        return std::unexpected(std::string{"non-positive"});
    }
    return v;
}

static std::expected<void, int> check_void(bool ok) {
    if (!ok) {
        return std::unexpected(42);
    }
    return {};
}

int main() {
    auto ok = parse_positive(21)
                  .and_then([](int x) -> std::expected<int, std::string> { return x * 2; })
                  .transform([](int x) { return x + 1; });
    if (!ok.has_value() || ok.value() != 43) {
        return 1;
    }
    auto bad = parse_positive(-3);
    if (bad.has_value() || bad.error() != "non-positive") {
        return 2;
    }
    auto v_ok = check_void(true);
    auto v_bad = check_void(false);
    if (!v_ok.has_value() || v_bad.has_value() || v_bad.error() != 42) {
        return 3;
    }
    return 0;
}
]=])

file(WRITE "${_probe_src}/probe_stop_token.cpp" [=[
#include <atomic>
#include <stop_token>
#include <thread>

int main() {
    std::stop_source source;
    std::stop_token token = source.get_token();
    if (!token.stop_possible() || token.stop_requested()) {
        return 1;
    }
    std::atomic<int> callback_hits{0};
    std::stop_callback cb(token, [&callback_hits] {
        callback_hits.fetch_add(1, std::memory_order_relaxed);
    });
    std::thread stopper([&source] {
        (void)source.request_stop();
    });
    stopper.join();
    if (!token.stop_requested() || callback_hits.load(std::memory_order_relaxed) != 1) {
        return 2;
    }
    // Registering a callback on an already-stopped token must fire synchronously.
    std::stop_callback late_cb(token, [&callback_hits] {
        callback_hits.fetch_add(1, std::memory_order_relaxed);
    });
    if (callback_hits.load(std::memory_order_relaxed) != 2) {
        return 3;
    }
    return 0;
}
]=])

function(_synapse_json_escape raw out_var)
    string(REPLACE "\\" "\\\\" _v "${raw}")
    string(REPLACE "\"" "\\\"" _v "${_v}")
    string(REPLACE "\r" "" _v "${_v}")
    string(REPLACE "\n" "\\n" _v "${_v}")
    string(REPLACE "\t" "\\t" _v "${_v}")
    set(${out_var} "${_v}" PARENT_SCOPE)
endfunction()

set(_cfg_cmd "${CMAKE_COMMAND}" -S "${_probe_src}" -B "${_probe_bld}"
    "-DCMAKE_BUILD_TYPE=${_probe_config}")
if(DEFINED SYNAPSE_PROBE_GENERATOR AND NOT "${SYNAPSE_PROBE_GENERATOR}" STREQUAL "")
    list(APPEND _cfg_cmd -G "${SYNAPSE_PROBE_GENERATOR}")
endif()
if(DEFINED SYNAPSE_PROBE_GENERATOR_PLATFORM AND NOT "${SYNAPSE_PROBE_GENERATOR_PLATFORM}" STREQUAL "")
    list(APPEND _cfg_cmd -A "${SYNAPSE_PROBE_GENERATOR_PLATFORM}")
endif()
if(DEFINED SYNAPSE_PROBE_GENERATOR_TOOLSET AND NOT "${SYNAPSE_PROBE_GENERATOR_TOOLSET}" STREQUAL "")
    list(APPEND _cfg_cmd -T "${SYNAPSE_PROBE_GENERATOR_TOOLSET}")
endif()
if(DEFINED SYNAPSE_PROBE_CXX_COMPILER AND NOT "${SYNAPSE_PROBE_CXX_COMPILER}" STREQUAL "")
    list(APPEND _cfg_cmd "-DCMAKE_CXX_COMPILER=${SYNAPSE_PROBE_CXX_COMPILER}")
endif()
if(DEFINED SYNAPSE_PROBE_CXX_FLAGS AND NOT "${SYNAPSE_PROBE_CXX_FLAGS}" STREQUAL "")
    list(APPEND _cfg_cmd "-DCMAKE_CXX_FLAGS=${SYNAPSE_PROBE_CXX_FLAGS}")
endif()

execute_process(COMMAND ${_cfg_cmd}
    RESULT_VARIABLE _cfg_res
    OUTPUT_VARIABLE _cfg_out
    ERROR_VARIABLE _cfg_err)

set(PROBE_COMPILER_ID "unknown")
set(PROBE_COMPILER_VERSION "unknown")
set(PROBE_COMPILER_PATH "unknown")
set(PROBE_SYSTEM_NAME "${CMAKE_HOST_SYSTEM_NAME}")
set(PROBE_SYSTEM_VERSION "${CMAKE_HOST_SYSTEM_VERSION}")
set(_stdlib "unknown")
set(_expected_status "FAIL")
set(_expected_detail "")
set(_stop_token_status "FAIL")
set(_stop_token_detail "")

if(_cfg_res EQUAL 0 AND EXISTS "${_probe_bld}/probe_meta.cmake")
    include("${_probe_bld}/probe_meta.cmake")
    if(EXISTS "${_probe_bld}/probe_paths-${_probe_config}.cmake")
        include("${_probe_bld}/probe_paths-${_probe_config}.cmake")
    elseif(EXISTS "${_probe_bld}/probe_paths-.cmake")
        include("${_probe_bld}/probe_paths-.cmake")
    endif()

    # Probe stdlib
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_probe_bld}"
            --target probe_env --config "${_probe_config}"
        RESULT_VARIABLE _env_build_res OUTPUT_QUIET ERROR_QUIET)
    if(_env_build_res EQUAL 0 AND DEFINED PROBE_ENV_EXE AND EXISTS "${PROBE_ENV_EXE}")
        execute_process(COMMAND "${PROBE_ENV_EXE}"
            RESULT_VARIABLE _env_run_res
            OUTPUT_VARIABLE _env_out
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(_env_run_res EQUAL 0 AND NOT "${_env_out}" STREQUAL "")
            set(_stdlib "${_env_out}")
        endif()
    endif()

    # Probe <expected>
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_probe_bld}"
            --target probe_expected --config "${_probe_config}"
        RESULT_VARIABLE _exp_build_res
        OUTPUT_VARIABLE _exp_build_out
        ERROR_VARIABLE _exp_build_err)
    if(_exp_build_res EQUAL 0 AND DEFINED PROBE_EXPECTED_EXE AND EXISTS "${PROBE_EXPECTED_EXE}")
        execute_process(COMMAND "${PROBE_EXPECTED_EXE}"
            RESULT_VARIABLE _exp_run_res
            OUTPUT_VARIABLE _exp_run_out
            ERROR_VARIABLE _exp_run_err)
        if(_exp_run_res EQUAL 0)
            set(_expected_status "PASS")
            set(_expected_detail "compile+run succeeded")
        else()
            set(_expected_detail "runtime exit=${_exp_run_res}: ${_exp_run_out}${_exp_run_err}")
        endif()
    else()
        set(_expected_detail "compile failed (${_exp_build_res}): ${_exp_build_out}${_exp_build_err}")
    endif()

    # Probe <stop_token>
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_probe_bld}"
            --target probe_stop_token --config "${_probe_config}"
        RESULT_VARIABLE _st_build_res
        OUTPUT_VARIABLE _st_build_out
        ERROR_VARIABLE _st_build_err)
    if(_st_build_res EQUAL 0 AND DEFINED PROBE_STOP_TOKEN_EXE AND EXISTS "${PROBE_STOP_TOKEN_EXE}")
        execute_process(COMMAND "${PROBE_STOP_TOKEN_EXE}"
            RESULT_VARIABLE _st_run_res
            OUTPUT_VARIABLE _st_run_out
            ERROR_VARIABLE _st_run_err)
        if(_st_run_res EQUAL 0)
            set(_stop_token_status "PASS")
            set(_stop_token_detail "compile+run succeeded")
        else()
            set(_stop_token_detail "runtime exit=${_st_run_res}: ${_st_run_out}${_st_run_err}")
        endif()
    else()
        set(_stop_token_detail "compile failed (${_st_build_res}): ${_st_build_out}${_st_build_err}")
    endif()
else()
    set(_expected_detail "probe configure failed (${_cfg_res}): ${_cfg_out}${_cfg_err}")
    set(_stop_token_detail "probe configure failed (${_cfg_res})")
endif()

set(_overall "UNSUPPORTED")
if(_expected_status STREQUAL "PASS" AND _stop_token_status STREQUAL "PASS")
    set(_overall "SUPPORTED")
endif()

message(STATUS "SYNAPSE_CPP23_PROBE_SYSTEM=${PROBE_SYSTEM_NAME} ${PROBE_SYSTEM_VERSION}")
message(STATUS "SYNAPSE_CPP23_PROBE_COMPILER_ID=${PROBE_COMPILER_ID}")
message(STATUS "SYNAPSE_CPP23_PROBE_COMPILER_VERSION=${PROBE_COMPILER_VERSION}")
message(STATUS "SYNAPSE_CPP23_PROBE_STDLIB=${_stdlib}")
message(STATUS "SYNAPSE_CPP23_PROBE_EXPECTED=${_expected_status}")
message(STATUS "SYNAPSE_CPP23_PROBE_STOP_TOKEN=${_stop_token_status}")
message(STATUS "SYNAPSE_CPP23_PROBE_OVERALL=${_overall}")

if(DEFINED SYNAPSE_PROBE_OUTPUT_JSON AND NOT "${SYNAPSE_PROBE_OUTPUT_JSON}" STREQUAL "")
    get_filename_component(_json_parent "${SYNAPSE_PROBE_OUTPUT_JSON}" DIRECTORY)
    if(NOT "${_json_parent}" STREQUAL "")
        file(MAKE_DIRECTORY "${_json_parent}")
    endif()
    _synapse_json_escape("${PROBE_SYSTEM_NAME}" _j_sys)
    _synapse_json_escape("${PROBE_SYSTEM_VERSION}" _j_sys_ver)
    _synapse_json_escape("${PROBE_COMPILER_ID}" _j_cid)
    _synapse_json_escape("${PROBE_COMPILER_VERSION}" _j_cver)
    _synapse_json_escape("${_stdlib}" _j_stdlib)
    _synapse_json_escape("${_expected_detail}" _j_exp_det)
    _synapse_json_escape("${_stop_token_detail}" _j_st_det)
    set(_exp_bool "false")
    if(_expected_status STREQUAL "PASS")
        set(_exp_bool "true")
    endif()
    set(_st_bool "false")
    if(_stop_token_status STREQUAL "PASS")
        set(_st_bool "true")
    endif()
    set(_json "{}")
    string(JSON _json SET "${_json}" system_name "\"${_j_sys}\"")
    string(JSON _json SET "${_json}" system_version "\"${_j_sys_ver}\"")
    string(JSON _json SET "${_json}" compiler_id "\"${_j_cid}\"")
    string(JSON _json SET "${_json}" compiler_version "\"${_j_cver}\"")
    string(JSON _json SET "${_json}" stdlib "\"${_j_stdlib}\"")
    string(JSON _json SET "${_json}" expected_supported "${_exp_bool}")
    string(JSON _json SET "${_json}" stop_token_supported "${_st_bool}")
    string(JSON _json SET "${_json}" overall_status "\"${_overall}\"")
    string(JSON _json SET "${_json}" expected_detail "\"${_j_exp_det}\"")
    string(JSON _json SET "${_json}" stop_token_detail "\"${_j_st_det}\"")
    file(WRITE "${SYNAPSE_PROBE_OUTPUT_JSON}" "${_json}\n")
endif()

if(_cleanup_temp)
    file(REMOVE_RECURSE "${_probe_root}")
endif()

if(NOT _overall STREQUAL "SUPPORTED" AND NOT SYNAPSE_PROBE_ALLOW_UNSUPPORTED)
    message(FATAL_ERROR
        "C++23 toolchain capability probe failed (expected=${_expected_status}, stop_token=${_stop_token_status}). "
        "Expected detail: ${_expected_detail} | Stop-token detail: ${_stop_token_detail}")
endif()

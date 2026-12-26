cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED SYNAPSE_SOURCE_DIR)
    get_filename_component(SYNAPSE_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
endif()
get_filename_component(SYNAPSE_SOURCE_DIR "${SYNAPSE_SOURCE_DIR}" ABSOLUTE)
if(NOT DEFINED SYNAPSE_CONSUMER_BINARY_DIR)
    message(FATAL_ERROR "SYNAPSE_CONSUMER_BINARY_DIR must name a consumer build directory")
endif()
if(NOT DEFINED SYNAPSE_CONSUMER_MODE OR SYNAPSE_CONSUMER_MODE STREQUAL "")
    set(SYNAPSE_CONSUMER_MODE "subdirectory")
endif()

# Each CTest invocation configures a fresh tree without deleting an existing one.
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef consumer_run)
set(run_root "${SYNAPSE_CONSUMER_BINARY_DIR}/run-${SYNAPSE_CONSUMER_MODE}-${consumer_run}")

function(_append_toolchain_args list_var)
    set(_args "${${list_var}}")
    if(DEFINED SYNAPSE_CONSUMER_GENERATOR AND NOT SYNAPSE_CONSUMER_GENERATOR STREQUAL "")
        list(APPEND _args -G "${SYNAPSE_CONSUMER_GENERATOR}")
    endif()
    if(DEFINED SYNAPSE_CONSUMER_CXX_COMPILER AND NOT SYNAPSE_CONSUMER_CXX_COMPILER STREQUAL "")
        list(APPEND _args "-DCMAKE_CXX_COMPILER=${SYNAPSE_CONSUMER_CXX_COMPILER}")
    endif()
    if(DEFINED SYNAPSE_CONSUMER_GENERATOR_PLATFORM AND NOT SYNAPSE_CONSUMER_GENERATOR_PLATFORM STREQUAL "")
        list(APPEND _args -A "${SYNAPSE_CONSUMER_GENERATOR_PLATFORM}")
    endif()
    if(DEFINED SYNAPSE_CONSUMER_GENERATOR_TOOLSET AND NOT SYNAPSE_CONSUMER_GENERATOR_TOOLSET STREQUAL "")
        list(APPEND _args -T "${SYNAPSE_CONSUMER_GENERATOR_TOOLSET}")
    endif()
    if(DEFINED SYNAPSE_CONSUMER_CONFIG AND NOT SYNAPSE_CONSUMER_CONFIG STREQUAL "")
        list(APPEND _args "-DCMAKE_BUILD_TYPE=${SYNAPSE_CONSUMER_CONFIG}")
    endif()
    set(${list_var} "${_args}" PARENT_SCOPE)
endfunction()

function(_append_local_dep_args list_var)
    set(_args "${${list_var}}")
    if(DEFINED SYNAPSE_OFFLINE_DEPS_DIR AND NOT SYNAPSE_OFFLINE_DEPS_DIR STREQUAL "")
        list(APPEND _args "-DSYNAPSE_OFFLINE_DEPS_DIR=${SYNAPSE_OFFLINE_DEPS_DIR}")
    endif()
    if(DEFINED SYNAPSE_JSONCONS_LOCAL_SOURCE AND NOT SYNAPSE_JSONCONS_LOCAL_SOURCE STREQUAL "")
        list(APPEND _args "-DSYNAPSE_JSONCONS_LOCAL_SOURCE=${SYNAPSE_JSONCONS_LOCAL_SOURCE}")
    endif()
    if(DEFINED SYNAPSE_SRELL_LOCAL_SOURCE AND NOT SYNAPSE_SRELL_LOCAL_SOURCE STREQUAL "")
        list(APPEND _args "-DSYNAPSE_SRELL_LOCAL_SOURCE=${SYNAPSE_SRELL_LOCAL_SOURCE}")
    endif()
    set(${list_var} "${_args}" PARENT_SCOPE)
endfunction()

function(_build_and_run_consumer binary_dir label)
    set(_build_cmd "${CMAKE_COMMAND}" --build "${binary_dir}" --parallel 4)
    if(DEFINED SYNAPSE_CONSUMER_CONFIG AND NOT SYNAPSE_CONSUMER_CONFIG STREQUAL "")
        list(APPEND _build_cmd --config "${SYNAPSE_CONSUMER_CONFIG}")
    endif()
    execute_process(COMMAND ${_build_cmd} RESULT_VARIABLE _build_res)
    if(NOT _build_res EQUAL 0)
        message(FATAL_ERROR "${label} build failed (${_build_res})")
    endif()

    set(_ctest_cmd "${CMAKE_CTEST_COMMAND}" --test-dir "${binary_dir}" --output-on-failure --no-tests=error)
    if(DEFINED SYNAPSE_CONSUMER_CONFIG AND NOT SYNAPSE_CONSUMER_CONFIG STREQUAL "")
        list(APPEND _ctest_cmd -C "${SYNAPSE_CONSUMER_CONFIG}")
    endif()
    execute_process(COMMAND ${_ctest_cmd} RESULT_VARIABLE _run_res)
    if(NOT _run_res EQUAL 0)
        message(FATAL_ERROR "${label} execution failed (${_run_res})")
    endif()
endfunction()

function(_verify_installed_prefix install_prefix sdk_build_dir)
    foreach(_required_file IN ITEMS
            include/synapse/mcp.hpp
            include/synapse/server.hpp
            include/synapse/protocol.hpp
            include/synapse/transport.hpp
            include/synapse/handlers.hpp
            include/synapse/errors.hpp
            include/synapse/server_options.hpp
            include/synapse/detail/schema_validator.hpp
            include/nlohmann/json.hpp
            include/synapse_deps/jsoncons/jsoncons/json.hpp
            include/synapse_deps/srell/srell.hpp
            include/synapse_deps/srell/srell_ucfdata2.h
            include/synapse_deps/srell/srell_updata3.h
            share/cmake/synapse_mcp/synapse_mcpConfig.cmake
            share/cmake/synapse_mcp/synapse_mcpConfigVersion.cmake
            share/cmake/synapse_mcp/synapse_mcpTargets.cmake
            share/licenses/synapse_mcp/THIRD_PARTY_NOTICES.txt
            share/licenses/synapse_mcp/LICENSE
            share/licenses/synapse_mcp/nlohmann-json-NOTICE.txt
            share/licenses/synapse_mcp/jsoncons-LICENSE.txt
            share/licenses/synapse_mcp/srell-license.txt
            share/licenses/synapse_mcp/srell-unicode-notices.txt)
        if(NOT EXISTS "${install_prefix}/${_required_file}")
            message(FATAL_ERROR "Installed prefix missing required file: ${_required_file}")
        endif()
    endforeach()

    # Strictly exclude deprecated experimental v0.2 headers from installed prefix.
    foreach(_excluded_file IN ITEMS
            include/synapse/client.hpp
            include/synapse/process_transport.hpp
            include/synapse/sse_transport.hpp)
        if(EXISTS "${install_prefix}/${_excluded_file}")
            message(FATAL_ERROR "Deprecated experimental header must NOT be installed: ${_excluded_file}")
        endif()
    endforeach()

    # Verify exported CMake files are relocatable (no build/source tree path leaks).
    foreach(_cmake_file IN ITEMS
            share/cmake/synapse_mcp/synapse_mcpConfig.cmake
            share/cmake/synapse_mcp/synapse_mcpTargets.cmake)
        file(READ "${install_prefix}/${_cmake_file}" _cmake_content)
        string(FIND "${_cmake_content}" "${SYNAPSE_SOURCE_DIR}" _src_leak)
        string(FIND "${_cmake_content}" "${sdk_build_dir}" _bld_leak)
        if(NOT _src_leak EQUAL -1 OR NOT _bld_leak EQUAL -1)
            message(FATAL_ERROR "Installed ${_cmake_file} is not relocatable (contains build/source tree paths)")
        endif()
    endforeach()

    # Verify aggregated THIRD_PARTY_NOTICES.txt contains all required licenses & Unicode notices.
    file(READ "${install_prefix}/share/licenses/synapse_mcp/THIRD_PARTY_NOTICES.txt" _notices)
    foreach(_pattern IN ITEMS
            "MIT License"
            "Synapse MCP Contributors"
            "Niels Lohmann"
            "3\\.11\\.3"
            "Boost Software License - Version 1\\.0"
            "Daniel Parker"
            "SRELL"
            "Nozomu Katoo"
            "Redistribution and use in source and binary forms"
            "Unicode"
            "https://www\\.unicode\\.org/terms_of_use\\.html")
        if(NOT _notices MATCHES "${_pattern}")
            message(FATAL_ERROR "Installed THIRD_PARTY_NOTICES.txt missing expected notice pattern: ${_pattern}")
        endif()
    endforeach()
endfunction()

if(SYNAPSE_CONSUMER_MODE STREQUAL "subdirectory")
    set(configure_command "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}/tests/consumer"
        -B "${run_root}"
        "-DSYNAPSE_SOURCE_DIR=${SYNAPSE_SOURCE_DIR}")
    _append_toolchain_args(configure_command)
    _append_local_dep_args(configure_command)

    if(SYNAPSE_CONSUMER_PARENT_DEPENDENCY)
        list(APPEND configure_command
            "-DSYNAPSE_CONSUMER_PARENT_DEPENDENCY=${SYNAPSE_CONSUMER_PARENT_DEPENDENCY}")
        execute_process(COMMAND ${configure_command} RESULT_VARIABLE configure_result
            OUTPUT_VARIABLE configure_output ERROR_VARIABLE configure_error)
        if(SYNAPSE_CONSUMER_PARENT_DEPENDENCY STREQUAL "nlohmann")
            set(expected_rejection "Pre-existing nlohmann/json target is incompatible")
        elseif(SYNAPSE_CONSUMER_PARENT_DEPENDENCY STREQUAL "jsoncons")
            set(expected_rejection "Pre-existing jsoncons target has unqualified provenance/correction")
        else()
            message(FATAL_ERROR "Unknown parent dependency fixture")
        endif()
        if(configure_result EQUAL 0 OR NOT "${configure_output}${configure_error}" MATCHES "${expected_rejection}")
            message(FATAL_ERROR "Parent dependency was not rejected as required: ${configure_output}${configure_error}")
        endif()
        message(STATUS "Parent ${SYNAPSE_CONSUMER_PARENT_DEPENDENCY} target rejected as required")
        return()
    endif()

    execute_process(COMMAND ${configure_command} RESULT_VARIABLE configure_result)
    if(NOT configure_result EQUAL 0)
        message(FATAL_ERROR "Clean consumer configuration failed (${configure_result})")
    endif()
    _build_and_run_consumer("${run_root}" "Clean add_subdirectory consumer")
    return()
endif()

if(SYNAPSE_CONSUMER_MODE STREQUAL "fetchcontent")
    set(configure_command "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}/tests/consumer/fetchcontent"
        -B "${run_root}"
        "-DSYNAPSE_SOURCE_DIR=${SYNAPSE_SOURCE_DIR}")
    _append_toolchain_args(configure_command)
    _append_local_dep_args(configure_command)

    execute_process(COMMAND ${configure_command} RESULT_VARIABLE configure_result)
    if(NOT configure_result EQUAL 0)
        message(FATAL_ERROR "FetchContent consumer configuration failed (${configure_result})")
    endif()
    _build_and_run_consumer("${run_root}" "FetchContent consumer")
    return()
endif()

if(SYNAPSE_CONSUMER_MODE STREQUAL "find_package")
    set(sdk_build_dir "${run_root}/sdk-build")
    set(install_prefix "${run_root}/install")
    set(consumer_build_dir "${run_root}/consumer-build")

    set(sdk_configure_cmd "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}"
        -B "${sdk_build_dir}"
        -DSYNAPSE_MCP_BUILD_EXAMPLES=OFF
        -DSYNAPSE_MCP_BUILD_TESTS=OFF
        -DSYNAPSE_MCP_INSTALL=ON)
    _append_toolchain_args(sdk_configure_cmd)
    _append_local_dep_args(sdk_configure_cmd)
    execute_process(COMMAND ${sdk_configure_cmd} RESULT_VARIABLE _res)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "SDK install-mode configure failed (${_res})")
    endif()

    set(install_cmd "${CMAKE_COMMAND}" --install "${sdk_build_dir}" --prefix "${install_prefix}")
    if(DEFINED SYNAPSE_CONSUMER_CONFIG AND NOT SYNAPSE_CONSUMER_CONFIG STREQUAL "")
        list(APPEND install_cmd --config "${SYNAPSE_CONSUMER_CONFIG}")
    endif()
    execute_process(COMMAND ${install_cmd} RESULT_VARIABLE _res)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "SDK cmake --install failed (${_res})")
    endif()

    _verify_installed_prefix("${install_prefix}" "${sdk_build_dir}")

    # Delete the SDK build tree before configuring consumer to prove standalone relocatability.
    file(REMOVE_RECURSE "${sdk_build_dir}")

    set(consumer_cfg_cmd "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}/tests/consumer/find_package"
        -B "${consumer_build_dir}"
        "-DCMAKE_PREFIX_PATH=${install_prefix}")
    _append_toolchain_args(consumer_cfg_cmd)
    execute_process(COMMAND ${consumer_cfg_cmd} RESULT_VARIABLE _res)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "find_package consumer configure failed (${_res})")
    endif()

    _build_and_run_consumer("${consumer_build_dir}" "find_package consumer")
    return()
endif()

if(SYNAPSE_CONSUMER_MODE STREQUAL "offline")
    find_package(Git REQUIRED QUIET)
    if(NOT DEFINED SYNAPSE_JSONCONS_LOCAL_SOURCE OR NOT EXISTS "${SYNAPSE_JSONCONS_LOCAL_SOURCE}"
            OR NOT DEFINED SYNAPSE_SRELL_LOCAL_SOURCE OR NOT EXISTS "${SYNAPSE_SRELL_LOCAL_SOURCE}")
        message(FATAL_ERROR
            "Offline consumer test requires existing SYNAPSE_JSONCONS_LOCAL_SOURCE and SYNAPSE_SRELL_LOCAL_SOURCE")
    endif()

    set(offline_dir "${run_root}/offline-deps")
    file(MAKE_DIRECTORY "${offline_dir}")
    set(jsoncons_bundle "${offline_dir}/jsoncons.bundle")
    set(srell_bundle "${offline_dir}/srell.bundle")

    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${SYNAPSE_JSONCONS_LOCAL_SOURCE}"
            bundle create "${jsoncons_bundle}" HEAD
        RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Failed to create jsoncons.bundle: ${_out}${_err}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${SYNAPSE_SRELL_LOCAL_SOURCE}"
            bundle create "${srell_bundle}" HEAD
        RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Failed to create srell.bundle: ${_out}${_err}")
    endif()

    file(SHA256 "${jsoncons_bundle}" _jsoncons_bundle_sha_before)
    file(SHA256 "${srell_bundle}" _srell_bundle_sha_before)
    if(UNIX)
        execute_process(COMMAND chmod a-w "${jsoncons_bundle}" "${srell_bundle}" RESULT_VARIABLE _chmod_res)
    endif()

    set(_net_block_env
        "${CMAKE_COMMAND}" -E env
        http_proxy=http://127.0.0.1:1
        https_proxy=http://127.0.0.1:1
        HTTP_PROXY=http://127.0.0.1:1
        HTTPS_PROXY=http://127.0.0.1:1
        all_proxy=http://127.0.0.1:1
        ALL_PROXY=http://127.0.0.1:1
        GIT_TERMINAL_PROMPT=0)

    # 1. Positive offline build + install + find_package consumer using SYNAPSE_OFFLINE_DEPS_DIR bundles.
    set(sdk_build_dir "${run_root}/sdk-offline-build")
    set(install_prefix "${run_root}/sdk-offline-install")
    set(consumer_build_dir "${run_root}/consumer-offline-build")

    set(sdk_cfg_cmd ${_net_block_env} "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}"
        -B "${sdk_build_dir}"
        -DSYNAPSE_MCP_BUILD_EXAMPLES=OFF
        -DSYNAPSE_MCP_BUILD_TESTS=OFF
        -DSYNAPSE_MCP_INSTALL=ON
        "-DSYNAPSE_OFFLINE_DEPS_DIR=${offline_dir}")
    _append_toolchain_args(sdk_cfg_cmd)
    execute_process(COMMAND ${sdk_cfg_cmd} RESULT_VARIABLE _res)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Offline SDK configure via SYNAPSE_OFFLINE_DEPS_DIR failed (${_res})")
    endif()

    set(install_cmd "${CMAKE_COMMAND}" --install "${sdk_build_dir}" --prefix "${install_prefix}")
    if(DEFINED SYNAPSE_CONSUMER_CONFIG AND NOT SYNAPSE_CONSUMER_CONFIG STREQUAL "")
        list(APPEND install_cmd --config "${SYNAPSE_CONSUMER_CONFIG}")
    endif()
    execute_process(COMMAND ${install_cmd} RESULT_VARIABLE _res)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Offline SDK install failed (${_res})")
    endif()

    _verify_installed_prefix("${install_prefix}" "${sdk_build_dir}")

    # Confirm read-only offline bundle inputs were never mutated.
    file(SHA256 "${jsoncons_bundle}" _jsoncons_bundle_sha_after)
    file(SHA256 "${srell_bundle}" _srell_bundle_sha_after)
    if(NOT _jsoncons_bundle_sha_before STREQUAL _jsoncons_bundle_sha_after
            OR NOT _srell_bundle_sha_before STREQUAL _srell_bundle_sha_after)
        message(FATAL_ERROR "Offline bundle files were unexpectedly modified during configure/install")
    endif()

    # Delete SDK build tree and verify offline find_package consumer compiles & runs with network blocked.
    file(REMOVE_RECURSE "${sdk_build_dir}")
    set(consumer_cfg_cmd ${_net_block_env} "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}/tests/consumer/find_package"
        -B "${consumer_build_dir}"
        "-DCMAKE_PREFIX_PATH=${install_prefix}")
    _append_toolchain_args(consumer_cfg_cmd)
    execute_process(COMMAND ${consumer_cfg_cmd} RESULT_VARIABLE _res)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Offline find_package consumer configure failed (${_res})")
    endif()
    _build_and_run_consumer("${consumer_build_dir}" "Offline find_package consumer")

    # 2. Negative test: empty SYNAPSE_OFFLINE_DEPS_DIR must fail closed (refuse network fallback).
    set(empty_offline_dir "${run_root}/empty-offline")
    file(MAKE_DIRECTORY "${empty_offline_dir}")
    set(neg_empty_cmd ${_net_block_env} "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}"
        -B "${run_root}/neg-empty-build"
        -DSYNAPSE_MCP_BUILD_EXAMPLES=OFF
        -DSYNAPSE_MCP_BUILD_TESTS=OFF
        "-DSYNAPSE_OFFLINE_DEPS_DIR=${empty_offline_dir}")
    _append_toolchain_args(neg_empty_cmd)
    execute_process(COMMAND ${neg_empty_cmd} RESULT_VARIABLE _res
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _combined "${_out} ${_err}")
    if(_res EQUAL 0 OR NOT _combined MATCHES "refusing network fallback")
        message(FATAL_ERROR "Empty SYNAPSE_OFFLINE_DEPS_DIR was not rejected fail-closed: ${_out}${_err}")
    endif()

    # 3. Negative test: nonexistent explicit SYNAPSE_JSONCONS_LOCAL_SOURCE must fail closed.
    set(neg_missing_cmd ${_net_block_env} "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}"
        -B "${run_root}/neg-missing-build"
        -DSYNAPSE_MCP_BUILD_EXAMPLES=OFF
        -DSYNAPSE_MCP_BUILD_TESTS=OFF
        "-DSYNAPSE_JSONCONS_LOCAL_SOURCE=${run_root}/does-not-exist.bundle")
    _append_toolchain_args(neg_missing_cmd)
    execute_process(COMMAND ${neg_missing_cmd} RESULT_VARIABLE _res
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _combined "${_out} ${_err}")
    if(_res EQUAL 0 OR NOT _combined MATCHES "does not exist")
        message(FATAL_ERROR "Missing SYNAPSE_JSONCONS_LOCAL_SOURCE was not rejected fail-closed: ${_out}${_err}")
    endif()

    # 4. Negative tamper test: 1-byte tamper committed into offline jsoncons bundle must fail closed.
    set(tampered_repo "${run_root}/tampered-jsoncons-repo")
    set(tampered_bundle "${run_root}/tampered-jsoncons.bundle")
    execute_process(COMMAND "${GIT_EXECUTABLE}" -c protocol.file.allow=always -c core.autocrlf=false
            clone --no-hardlinks "${jsoncons_bundle}" "${tampered_repo}"
        RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Failed to create tampered jsoncons fixture: ${_out}${_err}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${tampered_repo}" rev-parse HEAD
        RESULT_VARIABLE _res OUTPUT_VARIABLE _base_commit OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Failed to inspect base commit of tampered jsoncons fixture")
    endif()
    if(NOT EXISTS "${tampered_repo}/.git/shallow")
        file(WRITE "${tampered_repo}/.git/shallow" "${_base_commit}\n")
    endif()
    file(APPEND "${tampered_repo}/include/jsoncons_ext/jsonschema/common/keyword_validator.hpp" " ")
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${tampered_repo}"
            -c user.name=Test -c user.email=test@example.invalid
            commit --amend -am "1-byte tamper"
        RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Failed to commit tampered jsoncons fixture: ${_out}${_err}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${tampered_repo}"
            bundle create "${tampered_bundle}" HEAD
        RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Failed to create tampered jsoncons bundle: ${_out}${_err}")
    endif()
    set(neg_tamper_cmd ${_net_block_env} "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}"
        -B "${run_root}/neg-tamper-build"
        -DSYNAPSE_MCP_BUILD_EXAMPLES=OFF
        -DSYNAPSE_MCP_BUILD_TESTS=OFF
        "-DSYNAPSE_JSONCONS_LOCAL_SOURCE=${tampered_bundle}"
        "-DSYNAPSE_SRELL_LOCAL_SOURCE=${srell_bundle}")
    _append_toolchain_args(neg_tamper_cmd)
    execute_process(COMMAND ${neg_tamper_cmd} RESULT_VARIABLE _res
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _combined "${_out} ${_err}")
    if(_res EQUAL 0 OR NOT _combined MATCHES "(not found in offline source|commit mismatch|preimage/postimage mismatch)")
        message(FATAL_ERROR "Tampered offline jsoncons bundle was accepted/wrong error: ${_out}${_err}")
    endif()

    # 5. Negative tamper test: 1-byte post-configure tamper in offline build tree must fail closed on reconfigure.
    set(reconfig_build "${run_root}/neg-reconfig-tamper")
    set(reconfig_cmd ${_net_block_env} "${CMAKE_COMMAND}"
        -S "${SYNAPSE_SOURCE_DIR}"
        -B "${reconfig_build}"
        -DSYNAPSE_MCP_BUILD_EXAMPLES=OFF
        -DSYNAPSE_MCP_BUILD_TESTS=OFF
        "-DSYNAPSE_OFFLINE_DEPS_DIR=${offline_dir}")
    _append_toolchain_args(reconfig_cmd)
    execute_process(COMMAND ${reconfig_cmd} RESULT_VARIABLE _res)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "Initial offline configure for tamper-reconfigure test failed (${_res})")
    endif()
    file(APPEND "${reconfig_build}/_deps/synapse_jsoncons-src/include/jsoncons_ext/jsonschema/common/keyword_validator.hpp" " ")
    execute_process(COMMAND ${reconfig_cmd} RESULT_VARIABLE _res
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _combined "${_out} ${_err}")
    if(_res EQUAL 0 OR NOT _combined MATCHES "preimage/postimage mismatch")
        message(FATAL_ERROR "1-byte post-configure tamper in offline checkout was not rejected: ${_out}${_err}")
    endif()

    message(STATUS "Offline bundle build, install, find_package, immutability, and fail-closed tamper tests passed")
    return()
endif()

message(FATAL_ERROR "Unknown SYNAPSE_CONSUMER_MODE: ${SYNAPSE_CONSUMER_MODE}")

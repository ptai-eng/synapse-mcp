cmake_minimum_required(VERSION 3.20)
find_package(Git REQUIRED QUIET)
include("${CMAKE_CURRENT_LIST_DIR}/patches/JsonconsManifest.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/patches/SrellManifest.cmake")
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef run)
set(fixture "${TEST_BINARY_DIR}/provenance-${run}")
set(prefix include/jsoncons_ext/jsonschema)

function(git_command)
    execute_process(COMMAND "${GIT_EXECUTABLE}" ${ARGN} RESULT_VARIABLE result
        OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Fixture Git operation failed: ${output}${error}")
    endif()
endfunction()
function(qualify source kind expected)
    if(kind STREQUAL "jsoncons")
        set(script ApplyJsonconsPatch.cmake)
        set(variable JSONCONS_SOURCE_DIR)
    else()
        set(script QualifySrell.cmake)
        set(variable SRELL_SOURCE_DIR)
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" "-D${variable}=${source}"
        -P "${CMAKE_CURRENT_LIST_DIR}/${script}" RESULT_VARIABLE result
        OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(expected STREQUAL "pass")
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "Qualified fixture rejected: ${output}${error}")
        endif()
    elseif(result EQUAL 0 OR NOT "${output}${error}" MATCHES "${expected}")
        message(FATAL_ERROR "Unqualified fixture accepted/wrong error: ${output}${error}")
    endif()
endfunction()
function(restore_jsoncons)
    foreach(name IN LISTS SYNAPSE_JSONCONS_FILES)
        configure_file("${JSONCONS_SOURCE_DIR}/${prefix}/${name}" "${fixture}/${prefix}/${name}" COPYONLY)
    endforeach()
endfunction()

if(TEST_MODE STREQUAL "idempotent")
    foreach(attempt RANGE 1 2)
        qualify("${JSONCONS_SOURCE_DIR}" jsoncons pass)
    endforeach()
    return()
endif()

if(TEST_MODE STREQUAL "offline")
    # 1. Verify offline fetch + patch + SHA-256 qualification from both local repo and .bundle.
    set(offline_root "${fixture}-offline")
    file(MAKE_DIRECTORY "${offline_root}/bundles")
    git_command(-C "${JSONCONS_SOURCE_DIR}" bundle create "${offline_root}/bundles/jsoncons.bundle" HEAD)
    git_command(-C "${SRELL_SOURCE_DIR}" bundle create "${offline_root}/bundles/srell.bundle" HEAD)

    foreach(kind IN ITEMS repo bundle)
        if(kind STREQUAL "repo")
            set(jc_src "${JSONCONS_SOURCE_DIR}")
            set(sr_src "${SRELL_SOURCE_DIR}")
        else()
            set(jc_src "${offline_root}/bundles/jsoncons.bundle")
            set(sr_src "${offline_root}/bundles/srell.bundle")
        endif()

        set(jc_dst "${offline_root}/jc-${kind}")
        execute_process(COMMAND "${CMAKE_COMMAND}"
                "-DJSONCONS_SOURCE_DIR=${jc_dst}"
                -DJSONCONS_FETCH_ONLY=ON
                "-DSYNAPSE_JSONCONS_LOCAL_SOURCE=${jc_src}"
                -P "${CMAKE_CURRENT_LIST_DIR}/ApplyJsonconsPatch.cmake"
            RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _res EQUAL 0)
            message(FATAL_ERROR "Offline jsoncons fetch (${kind}) failed: ${_out}${_err}")
        endif()
        qualify("${jc_dst}" jsoncons pass)
        # 1-byte tamper in fetched offline checkout must fail SHA-256 verification.
        file(APPEND "${jc_dst}/${prefix}/common/keyword_validator.hpp" " ")
        qualify("${jc_dst}" jsoncons "preimage/postimage mismatch")

        set(sr_dst "${offline_root}/sr-${kind}")
        execute_process(COMMAND "${CMAKE_COMMAND}"
                "-DSRELL_SOURCE_DIR=${sr_dst}"
                -DSRELL_FETCH_ONLY=ON
                "-DSYNAPSE_SRELL_LOCAL_SOURCE=${sr_src}"
                -P "${CMAKE_CURRENT_LIST_DIR}/QualifySrell.cmake"
            RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _res EQUAL 0)
            message(FATAL_ERROR "Offline SRELL fetch (${kind}) failed: ${_out}${_err}")
        endif()
        qualify("${sr_dst}" srell pass)
        # 1-byte tamper in fetched offline SRELL checkout must fail qualification.
        file(APPEND "${sr_dst}/srell-src/srell.hpp" " ")
        qualify("${sr_dst}" srell "unrelated edits")
    endforeach()

    # 2. Verify SYNAPSE_OFFLINE_DEPS_DIR auto-resolution + missing-source fail-closed behavior.
    set(jc_auto "${offline_root}/jc-auto")
    execute_process(COMMAND "${CMAKE_COMMAND}"
            "-DJSONCONS_SOURCE_DIR=${jc_auto}"
            -DJSONCONS_FETCH_ONLY=ON
            "-DSYNAPSE_OFFLINE_DEPS_DIR=${offline_root}/bundles"
            -P "${CMAKE_CURRENT_LIST_DIR}/ApplyJsonconsPatch.cmake"
        RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _res EQUAL 0)
        message(FATAL_ERROR "SYNAPSE_OFFLINE_DEPS_DIR auto-resolution failed: ${_out}${_err}")
    endif()
    qualify("${jc_auto}" jsoncons pass)

    set(empty_dir "${offline_root}/empty")
    file(MAKE_DIRECTORY "${empty_dir}")
    execute_process(COMMAND "${CMAKE_COMMAND}"
            "-DJSONCONS_SOURCE_DIR=${offline_root}/jc-missing"
            -DJSONCONS_FETCH_ONLY=ON
            "-DSYNAPSE_OFFLINE_DEPS_DIR=${empty_dir}"
            -P "${CMAKE_CURRENT_LIST_DIR}/ApplyJsonconsPatch.cmake"
        RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _combined "${_out} ${_err}")
    if(_res EQUAL 0 OR NOT _combined MATCHES "refusing network fallback")
        message(FATAL_ERROR "Missing offline jsoncons did not fail closed: ${_out}${_err}")
    endif()

    # 3. Verify ThirdPartyNotices.cmake generates complete notices and fails closed if any notice is missing.
    if(DEFINED SYNAPSE_SOURCE_DIR AND EXISTS "${SYNAPSE_SOURCE_DIR}/LICENSE")
        set(notices_ok "${offline_root}/notices-ok")
        execute_process(COMMAND "${CMAKE_COMMAND}"
                "-DSYNAPSE_SOURCE_DIR=${SYNAPSE_SOURCE_DIR}"
                "-DSYNAPSE_JSONCONS_SOURCE_DIR=${JSONCONS_SOURCE_DIR}"
                "-DSYNAPSE_SRELL_SOURCE_DIR=${SRELL_SOURCE_DIR}"
                "-DSYNAPSE_NOTICES_OUTPUT_DIR=${notices_ok}"
                -P "${CMAKE_CURRENT_LIST_DIR}/ThirdPartyNotices.cmake"
            RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _res EQUAL 0)
            message(FATAL_ERROR "ThirdPartyNotices.cmake failed on valid inputs: ${_out}${_err}")
        endif()

        # Negative control: missing jsoncons LICENSE must fail closed.
        set(broken_jc "${offline_root}/broken-jc")
        file(MAKE_DIRECTORY "${broken_jc}")
        execute_process(COMMAND "${CMAKE_COMMAND}"
                "-DSYNAPSE_SOURCE_DIR=${SYNAPSE_SOURCE_DIR}"
                "-DSYNAPSE_JSONCONS_SOURCE_DIR=${broken_jc}"
                "-DSYNAPSE_SRELL_SOURCE_DIR=${SRELL_SOURCE_DIR}"
                "-DSYNAPSE_NOTICES_OUTPUT_DIR=${offline_root}/notices-bad-jc"
                -P "${CMAKE_CURRENT_LIST_DIR}/ThirdPartyNotices.cmake"
            RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        string(REGEX REPLACE "[ \t\r\n]+" " " _combined "${_out} ${_err}")
        if(_res EQUAL 0 OR NOT _combined MATCHES "Missing required license/notice file")
            message(FATAL_ERROR "ThirdPartyNotices.cmake did not fail closed on missing jsoncons LICENSE: ${_out}${_err}")
        endif()

        # Negative control: SRELL header stripped of Unicode notice must fail closed.
        set(broken_sr "${offline_root}/broken-sr")
        file(MAKE_DIRECTORY "${broken_sr}/srell-src")
        configure_file("${SRELL_SOURCE_DIR}/srell-src/license.txt" "${broken_sr}/srell-src/license.txt" COPYONLY)
        file(WRITE "${broken_sr}/srell-src/srell_ucfdata2.h" "// stripped header without terms\nstruct x {};\n")
        file(WRITE "${broken_sr}/srell-src/srell_updata3.h" "// stripped header without terms\nstruct y {};\n")
        execute_process(COMMAND "${CMAKE_COMMAND}"
                "-DSYNAPSE_SOURCE_DIR=${SYNAPSE_SOURCE_DIR}"
                "-DSYNAPSE_JSONCONS_SOURCE_DIR=${JSONCONS_SOURCE_DIR}"
                "-DSYNAPSE_SRELL_SOURCE_DIR=${broken_sr}"
                "-DSYNAPSE_NOTICES_OUTPUT_DIR=${offline_root}/notices-bad-sr"
                -P "${CMAKE_CURRENT_LIST_DIR}/ThirdPartyNotices.cmake"
            RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        string(REGEX REPLACE "[ \t\r\n]+" " " _combined "${_out} ${_err}")
        if(_res EQUAL 0 OR NOT _combined MATCHES "missing required Unicode copyright/terms notice")
            message(FATAL_ERROR "ThirdPartyNotices.cmake did not fail closed on missing Unicode notice: ${_out}${_err}")
        endif()
    endif()

    message(STATUS "Offline repo/bundle qualification, tamper rejection, and third-party notice fail-closed checks passed")
    return()
endif()
git_command(clone --no-hardlinks --no-checkout "${JSONCONS_SOURCE_DIR}" "${fixture}")
git_command(-C "${fixture}" config core.autocrlf false)
git_command(-C "${fixture}" checkout --detach HEAD)
# A pristine tree and the previously qualified NUL-only state both migrate.
qualify("${fixture}" jsoncons pass)
restore_jsoncons()
foreach(name IN LISTS SYNAPSE_JSONCONS_FILES)
    file(APPEND "${fixture}/${prefix}/${name}" "\n// deliberate tamper\n")
    qualify("${fixture}" jsoncons "preimage/postimage mismatch")
    restore_jsoncons()
    if(name STREQUAL "json_schema_factory.hpp")
        # Seventh-file-only is not a supported migration state.
        foreach(other IN LISTS SYNAPSE_JSONCONS_FILES)
            if(NOT other STREQUAL name)
                git_command(-C "${fixture}" checkout HEAD -- "${prefix}/${other}")
            endif()
        endforeach()
    else()
        git_command(-C "${fixture}" checkout HEAD -- "${prefix}/${name}")
    endif()
    qualify("${fixture}" jsoncons "preimage/postimage mismatch")
    restore_jsoncons()
    file(READ "${fixture}/${prefix}/${name}" text)
    string(REPLACE "\n" "\r\n" text "${text}")
    file(WRITE "${fixture}/${prefix}/${name}" "${text}")
    qualify("${fixture}" jsoncons "preimage/postimage mismatch")
    restore_jsoncons()
endforeach()
# Migrate only the exact previously committed six-header postimage.
git_command(-C "${fixture}" checkout HEAD -- "${prefix}/json_schema_factory.hpp")
qualify("${fixture}" jsoncons pass)
set(paths)
foreach(name IN LISTS SYNAPSE_JSONCONS_FILES)
    list(APPEND paths "${prefix}/${name}")
endforeach()
git_command(-C "${fixture}" checkout HEAD -- ${paths})
file(READ "${CMAKE_CURRENT_LIST_DIR}/patches/jsoncons-v1.10.0-pattern-range.patch" patch)
string(REPLACE "\r\n" "\n" patch "${patch}")
file(CONFIGURE OUTPUT "${fixture}-legacy.patch" CONTENT "${patch}" @ONLY NEWLINE_STYLE UNIX)
git_command(-C "${fixture}" apply --unidiff-zero "${fixture}-legacy.patch")
qualify("${fixture}" jsoncons pass)
file(APPEND "${fixture}/include/jsoncons/config/version.hpp" "\n// unrelated tamper\n")
qualify("${fixture}" jsoncons "unrelated edits")
git_command(-C "${fixture}" update-index --assume-unchanged include/jsoncons/config/version.hpp)
qualify("${fixture}" jsoncons "unqualified index flags")
git_command(-C "${fixture}" update-index --no-assume-unchanged include/jsoncons/config/version.hpp)
git_command(-C "${fixture}" update-index --skip-worktree include/jsoncons/config/version.hpp)
qualify("${fixture}" jsoncons "unqualified index flags")
git_command(-C "${fixture}" update-index --no-skip-worktree include/jsoncons/config/version.hpp)
git_command(-C "${fixture}" add include/jsoncons/config/version.hpp)
qualify("${fixture}" jsoncons "staged edits")
git_command(-C "${fixture}" reset HEAD -- include/jsoncons/config/version.hpp)
git_command(-C "${fixture}" checkout HEAD -- include/jsoncons/config/version.hpp)
restore_jsoncons()
file(WRITE "${fixture}/unexpected.hpp" "// unexpected dependency content\n")
qualify("${fixture}" jsoncons "untracked content")
# Keep the rejected fixture as evidence; do not delete source files.
set(srell_fixture "${fixture}-srell")
git_command(clone --no-hardlinks --no-checkout "${SRELL_SOURCE_DIR}" "${srell_fixture}")
git_command(-C "${srell_fixture}" config core.autocrlf false)
git_command(-C "${srell_fixture}" checkout --detach HEAD)
qualify("${srell_fixture}" srell pass)
foreach(name IN LISTS SYNAPSE_SRELL_FILES)
    file(APPEND "${srell_fixture}/${name}" "\n// deliberate tamper\n")
    qualify("${srell_fixture}" srell "unrelated edits")
    git_command(-C "${srell_fixture}" checkout HEAD -- "${name}")
endforeach()
file(WRITE "${srell_fixture}/unexpected.hpp" "// unexpected dependency content\n")
qualify("${srell_fixture}" srell "untracked content")
message(STATUS "All seven correction files, migration, mixed/LF/tampered/staged/untracked/unrelated states and SRELL identities qualified")

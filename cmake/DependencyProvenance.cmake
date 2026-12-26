# Shared fail-closed checks for owned header-only dependency checkouts.
cmake_minimum_required(VERSION 3.20)
include_guard(GLOBAL)
find_package(Git REQUIRED QUIET)

function(synapse_resolve_local_source out_var dep_name explicit_source)
    if(NOT "${explicit_source}" STREQUAL "")
        get_filename_component(_resolved "${explicit_source}" ABSOLUTE)
        if(NOT EXISTS "${_resolved}")
            message(FATAL_ERROR
                "Local source for ${dep_name} does not exist: ${_resolved} (refusing network fallback)")
        endif()
        set(${out_var} "${_resolved}" PARENT_SCOPE)
        return()
    endif()

    if(DEFINED SYNAPSE_OFFLINE_DEPS_DIR AND NOT "${SYNAPSE_OFFLINE_DEPS_DIR}" STREQUAL "")
        get_filename_component(_offline_root "${SYNAPSE_OFFLINE_DEPS_DIR}" ABSOLUTE)
        if(NOT IS_DIRECTORY "${_offline_root}")
            message(FATAL_ERROR
                "SYNAPSE_OFFLINE_DEPS_DIR does not exist or is not a directory: ${_offline_root} (refusing network fallback)")
        endif()
        foreach(_candidate IN LISTS ARGN)
            set(_path "${_offline_root}/${_candidate}")
            if(EXISTS "${_path}")
                set(${out_var} "${_path}" PARENT_SCOPE)
                return()
            endif()
        endforeach()
        string(JOIN ", " _candidate_list ${ARGN})
        message(FATAL_ERROR
            "SYNAPSE_OFFLINE_DEPS_DIR (${_offline_root}) does not contain a local source for ${dep_name} (checked: ${_candidate_list}); refusing network fallback")
    endif()

    set(${out_var} "" PARENT_SCOPE)
endfunction()

function(synapse_verify_checkout source commit)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" rev-parse HEAD
        RESULT_VARIABLE result OUTPUT_VARIABLE revision OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT result EQUAL 0 OR NOT revision STREQUAL commit)
        message(FATAL_ERROR "Dependency checkout commit mismatch: ${source}")
    endif()
    # Skip-worktree/assume-unchanged flags must not hide dependency edits.
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" ls-files -v
        RESULT_VARIABLE result OUTPUT_VARIABLE indexed)
    if(NOT result EQUAL 0 OR indexed MATCHES "(^|\n)[^H] ")
        message(FATAL_ERROR "Dependency has unqualified index flags: ${source}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" diff --cached --quiet HEAD
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Dependency has staged edits: ${source}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" ls-files --others
        RESULT_VARIABLE result OUTPUT_VARIABLE untracked)
    if(NOT result EQUAL 0 OR NOT untracked STREQUAL "")
        message(FATAL_ERROR "Dependency has untracked content: ${source}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" -c core.autocrlf=false
        diff --no-ext-diff --name-only HEAD -- RESULT_VARIABLE result OUTPUT_VARIABLE changed
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Cannot inspect dependency changes")
    endif()
    string(REPLACE "\n" ";" changed "${changed}")
    foreach(path IN LISTS changed)
        if(NOT path IN_LIST ARGN)
            message(FATAL_ERROR "Dependency has unrelated edits: ${path}")
        endif()
    endforeach()
endfunction()

function(synapse_fetch_checkout source url commit)
    set(local_source "")
    if(ARGC GREATER 3)
        set(local_source "${ARGV3}")
    endif()
    if(EXISTS "${source}/.git")
        return() # The caller must qualify this existing checkout, never reset it.
    endif()
    file(GLOB entries "${source}/*" "${source}/.*")
    if(entries)
        message(FATAL_ERROR "Pre-existing dependency source is unqualified: ${source}")
    endif()
    file(MAKE_DIRECTORY "${source}")

    if(NOT "${local_source}" STREQUAL "")
        get_filename_component(_local_abs "${local_source}" ABSOLUTE)
        if(NOT EXISTS "${_local_abs}")
            message(FATAL_ERROR
                "Local dependency source does not exist: ${_local_abs} (refusing network fallback)")
        endif()
        set(_safe_args
            -c protocol.file.allow=always
            -c core.autocrlf=false
            -c init.templateDir=
            -c "safe.directory=${_local_abs}"
            -c "safe.directory=${_local_abs}/.git")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" ${_safe_args}
                clone --no-hardlinks --no-checkout "${_local_abs}" "${source}"
            RESULT_VARIABLE _clone_result
            OUTPUT_VARIABLE _clone_output
            ERROR_VARIABLE _clone_error)
        if(NOT _clone_result EQUAL 0)
            message(FATAL_ERROR
                "Offline dependency clone failed from ${_local_abs} into ${source}: ${_clone_output}${_clone_error}")
        endif()
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" config core.autocrlf false
            RESULT_VARIABLE _cfg_result OUTPUT_VARIABLE _cfg_out ERROR_VARIABLE _cfg_err)
        if(NOT _cfg_result EQUAL 0)
            message(FATAL_ERROR "Failed to configure core.autocrlf in ${source}: ${_cfg_out}${_cfg_err}")
        endif()
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" cat-file -e "${commit}^{commit}"
            RESULT_VARIABLE _has_commit OUTPUT_QUIET ERROR_QUIET)
        if(NOT _has_commit EQUAL 0)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" -C "${source}" ${_safe_args}
                    fetch --no-tags "${_local_abs}" "${commit}"
                RESULT_VARIABLE _fetch_result
                OUTPUT_VARIABLE _fetch_out
                ERROR_VARIABLE _fetch_err)
            if(NOT _fetch_result EQUAL 0)
                message(FATAL_ERROR
                    "Pinned commit ${commit} not found in offline source ${_local_abs}: ${_fetch_out}${_fetch_err}")
            endif()
        endif()
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${source}" -c core.autocrlf=false
                checkout --detach "${commit}"
            RESULT_VARIABLE _co_result
            OUTPUT_VARIABLE _co_out
            ERROR_VARIABLE _co_err)
        if(NOT _co_result EQUAL 0)
            message(FATAL_ERROR
                "Failed to checkout pinned commit ${commit} from offline source ${_local_abs}: ${_co_out}${_co_err}")
        endif()
        # If cloned from a shallow bundle, parent objects may be absent; record the shallow graft
        # so subsequent git operations (such as re-bundling or history inspection) stay valid.
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" cat-file -p "${commit}"
            RESULT_VARIABLE _par_res OUTPUT_VARIABLE _commit_obj ERROR_QUIET)
        if(_par_res EQUAL 0 AND _commit_obj MATCHES "(^|\n)parent ([0-9a-fA-F]+)")
            set(_first_parent "${CMAKE_MATCH_2}")
            execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" cat-file -e "${_first_parent}^{commit}"
                RESULT_VARIABLE _has_parent OUTPUT_QUIET ERROR_QUIET)
            if(NOT _has_parent EQUAL 0 AND NOT EXISTS "${source}/.git/shallow")
                file(WRITE "${source}/.git/shallow" "${commit}\n")
            endif()
        endif()
        return()
    endif()

    foreach(arguments IN ITEMS "init" "config;core.autocrlf;false"
            "fetch;--depth=1;${url};${commit}" "checkout;--detach;FETCH_HEAD")
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" -c init.templateDir= ${arguments}
            RESULT_VARIABLE result)
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "Pinned dependency download failed: ${source}")
        endif()
    endforeach()
endfunction()

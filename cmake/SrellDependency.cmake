include_guard(GLOBAL)
include(FetchContent)
include("${CMAKE_CURRENT_LIST_DIR}/DependencyProvenance.cmake")
function(synapse_add_srell_dependency)
    set(SYNAPSE_OFFLINE_DEPS_DIR "" CACHE PATH
        "Optional offline root directory containing local mirrors/bundles for Synapse dependencies")
    set(SYNAPSE_SRELL_LOCAL_SOURCE "" CACHE PATH
        "Optional local Git repo, bare mirror, or .bundle for pinned SRELL 2026.07")
    if(TARGET synapse_srell OR TARGET srell::srell)
        get_property(owned GLOBAL PROPERTY SYNAPSE_OWNED_SRELL)
        if(NOT owned OR NOT TARGET synapse_srell)
            message(FATAL_ERROR "Pre-existing SRELL target has unqualified provenance")
        endif()
        get_target_property(source synapse_srell SYNAPSE_SRELL_SOURCE_DIR)
    else()
        get_property(declared GLOBAL PROPERTY _FetchContent_synapse_srell_savedDetails SET)
        FetchContent_GetProperties(synapse_srell)
        if(declared OR synapse_srell_POPULATED OR FETCHCONTENT_SOURCE_DIR_SYNAPSE_SRELL)
            message(FATAL_ERROR "Pre-existing SRELL declaration/source override is unqualified")
        endif()
        synapse_resolve_local_source(_local_srell "SRELL" "${SYNAPSE_SRELL_LOCAL_SOURCE}"
            srell srell.git srell.bundle)
        set(_download_args
            "-DSRELL_SOURCE_DIR=<SOURCE_DIR>"
            -DSRELL_FETCH_ONLY=ON)
        if(NOT "${_local_srell}" STREQUAL "")
            list(APPEND _download_args "-DSYNAPSE_SRELL_LOCAL_SOURCE=${_local_srell}")
        endif()
        FetchContent_Declare(synapse_srell
            SOURCE_DIR "${CMAKE_BINARY_DIR}/_deps/synapse_srell-src"
            SOURCE_SUBDIR synapse-no-upstream-cmake
            DOWNLOAD_COMMAND "${CMAKE_COMMAND}" ${_download_args}
                -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/QualifySrell.cmake")
        FetchContent_MakeAvailable(synapse_srell)
        set(source "${synapse_srell_SOURCE_DIR}")
        set(_install_includedir "${CMAKE_INSTALL_INCLUDEDIR}")
        if(_install_includedir STREQUAL "")
            set(_install_includedir "include")
        endif()
        add_library(synapse_srell INTERFACE)
        add_library(srell::srell ALIAS synapse_srell)
        set_target_properties(synapse_srell PROPERTIES EXPORT_NAME srell)
        target_include_directories(synapse_srell SYSTEM INTERFACE
            "$<BUILD_INTERFACE:${source}/srell-src>"
            "$<INSTALL_INTERFACE:${_install_includedir}/synapse_deps/srell>")
        set_property(TARGET synapse_srell PROPERTY SYNAPSE_SRELL_SOURCE_DIR "${source}")
        set_property(GLOBAL PROPERTY SYNAPSE_OWNED_SRELL TRUE)
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DSRELL_SOURCE_DIR=${source}"
        -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/QualifySrell.cmake" RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "SRELL dependency qualification failed")
    endif()
endfunction()

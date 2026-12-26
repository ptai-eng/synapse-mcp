include_guard(GLOBAL)
include(FetchContent)
include("${CMAKE_CURRENT_LIST_DIR}/DependencyProvenance.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/SrellDependency.cmake")
function(synapse_add_jsoncons_dependency)
    set(SYNAPSE_OFFLINE_DEPS_DIR "" CACHE PATH
        "Optional offline root directory containing local mirrors/bundles for Synapse dependencies")
    set(SYNAPSE_JSONCONS_LOCAL_SOURCE "" CACHE PATH
        "Optional local Git repo, bare mirror, or .bundle for pinned jsoncons v1.10.0")
    if(TARGET jsoncons OR TARGET jsoncons::jsoncons)
        get_property(owned GLOBAL PROPERTY SYNAPSE_OWNED_JSONCONS)
        if(NOT owned OR NOT TARGET jsoncons)
            message(FATAL_ERROR "Pre-existing jsoncons target has unqualified provenance/correction")
        endif()
        get_target_property(source jsoncons SYNAPSE_JSONCONS_SOURCE_DIR)
    else()
        get_property(declared GLOBAL PROPERTY _FetchContent_synapse_jsoncons_savedDetails SET)
        FetchContent_GetProperties(synapse_jsoncons)
        if(declared OR synapse_jsoncons_POPULATED OR FETCHCONTENT_SOURCE_DIR_SYNAPSE_JSONCONS)
            message(FATAL_ERROR "Pre-existing jsoncons declaration/source override has unqualified provenance/correction")
        endif()
        synapse_resolve_local_source(_local_jsoncons "jsoncons" "${SYNAPSE_JSONCONS_LOCAL_SOURCE}"
            jsoncons jsoncons.git jsoncons.bundle)
        set(_download_args
            "-DJSONCONS_SOURCE_DIR=<SOURCE_DIR>"
            -DJSONCONS_FETCH_ONLY=ON)
        if(NOT "${_local_jsoncons}" STREQUAL "")
            list(APPEND _download_args "-DSYNAPSE_JSONCONS_LOCAL_SOURCE=${_local_jsoncons}")
        endif()
        FetchContent_Declare(synapse_jsoncons
            SOURCE_DIR "${CMAKE_BINARY_DIR}/_deps/synapse_jsoncons-src"
            SOURCE_SUBDIR synapse-no-upstream-cmake
            DOWNLOAD_COMMAND "${CMAKE_COMMAND}" ${_download_args}
                -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ApplyJsonconsPatch.cmake"
            PATCH_COMMAND "${CMAKE_COMMAND}" "-DJSONCONS_SOURCE_DIR=<SOURCE_DIR>"
                -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ApplyJsonconsPatch.cmake")
        FetchContent_MakeAvailable(synapse_jsoncons)
        set(source "${synapse_jsoncons_SOURCE_DIR}")
        set(_install_includedir "${CMAKE_INSTALL_INCLUDEDIR}")
        if(_install_includedir STREQUAL "")
            set(_install_includedir "include")
        endif()
        add_library(jsoncons INTERFACE)
        add_library(jsoncons::jsoncons ALIAS jsoncons)
        set_target_properties(jsoncons PROPERTIES EXPORT_NAME jsoncons)
        target_include_directories(jsoncons SYSTEM INTERFACE
            "$<BUILD_INTERFACE:${source}/include>"
            "$<INSTALL_INTERFACE:${_install_includedir}/synapse_deps/jsoncons>")
        target_compile_options(jsoncons INTERFACE
            "$<$<AND:$<PLATFORM_ID:Windows>,$<CXX_COMPILER_ID:GNU>>:-Wa,-mbig-obj>"
            "$<$<AND:$<PLATFORM_ID:Windows>,$<CXX_COMPILER_ID:MSVC>>:/bigobj>")
        set_property(TARGET jsoncons PROPERTY SYNAPSE_JSONCONS_SOURCE_DIR "${source}")
        set_property(TARGET jsoncons PROPERTY SYNAPSE_JSONCONS_COMMIT "9e57e421285422d7aeeb5aa7dc839f6a19121ee6")
        set_property(TARGET jsoncons PROPERTY SYNAPSE_JSONCONS_QUALIFIED TRUE)
        set_property(GLOBAL PROPERTY SYNAPSE_OWNED_JSONCONS TRUE)
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DJSONCONS_SOURCE_DIR=${source}"
        -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ApplyJsonconsPatch.cmake" RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "jsoncons dependency correction qualification failed")
    endif()
    synapse_add_srell_dependency()
    target_link_libraries(jsoncons INTERFACE srell::srell)
endfunction()

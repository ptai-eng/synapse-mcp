cmake_minimum_required(VERSION 3.20)
project(synapse_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT DEFINED SYNAPSE_SOURCE_DIR)
    get_filename_component(SYNAPSE_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
endif()
get_filename_component(SYNAPSE_SOURCE_DIR "${SYNAPSE_SOURCE_DIR}" ABSOLUTE)
if(NOT EXISTS "${SYNAPSE_SOURCE_DIR}/include/synapse/protocol.hpp")
    message(FATAL_ERROR "SYNAPSE_SOURCE_DIR must name the SDK source root")
endif()

if(SYNAPSE_CONSUMER_PARENT_DEPENDENCY STREQUAL "nlohmann")
    add_library(parent_json INTERFACE)
    add_library(nlohmann_json::nlohmann_json ALIAS parent_json)
elseif(SYNAPSE_CONSUMER_PARENT_DEPENDENCY STREQUAL "jsoncons")
    add_library(jsoncons INTERFACE)
elseif(DEFINED SYNAPSE_CONSUMER_PARENT_DEPENDENCY
       AND NOT SYNAPSE_CONSUMER_PARENT_DEPENDENCY STREQUAL "")
    message(FATAL_ERROR "Unknown parent dependency fixture")
endif()

add_subdirectory("${SYNAPSE_SOURCE_DIR}" synapse-sdk)

if(NOT TARGET synapse::mcp)
    message(FATAL_ERROR "The SDK must provide synapse::mcp")
endif()
get_target_property(synapse_library_type synapse_mcp TYPE)
if(NOT synapse_library_type STREQUAL "INTERFACE_LIBRARY")
    message(FATAL_ERROR "synapse_mcp must remain an INTERFACE library")
endif()
if(NOT CMAKE_CXX_STANDARD EQUAL 17)
    message(FATAL_ERROR "Adding the SDK changed the parent C++17 default")
endif()

# A header-only dependency must not add compiled examples, tests or test frameworks
# to its embedding application's default build.
function(assert_header_only_subdirectory directory)
    get_property(directory_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(dependency_target IN LISTS directory_targets)
        get_target_property(dependency_type "${dependency_target}" TYPE)
        if(NOT dependency_type STREQUAL "INTERFACE_LIBRARY")
            message(FATAL_ERROR
                "SDK dependency build leaked target '${dependency_target}' (${dependency_type}); examples/tests must default OFF")
        endif()
    endforeach()
    get_property(child_directories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(child_directory IN LISTS child_directories)
        assert_header_only_subdirectory("${child_directory}")
    endforeach()
endfunction()
assert_header_only_subdirectory("${SYNAPSE_SOURCE_DIR}")

# Dependencies must expose their own header roots, never the consumer's root/include.
get_target_property(jsoncons_source jsoncons SYNAPSE_JSONCONS_SOURCE_DIR)
get_target_property(jsoncons_includes jsoncons INTERFACE_INCLUDE_DIRECTORIES)
get_target_property(srell_source synapse_srell SYNAPSE_SRELL_SOURCE_DIR)
get_target_property(srell_includes synapse_srell INTERFACE_INCLUDE_DIRECTORIES)
set(expected_includedir "${CMAKE_INSTALL_INCLUDEDIR}")
if(expected_includedir STREQUAL "")
    set(expected_includedir "include")
endif()
set(expected_jsoncons_includes
    "$<BUILD_INTERFACE:${jsoncons_source}/include>"
    "$<INSTALL_INTERFACE:${expected_includedir}/synapse_deps/jsoncons>")
set(expected_srell_includes
    "$<BUILD_INTERFACE:${srell_source}/srell-src>"
    "$<INSTALL_INTERFACE:${expected_includedir}/synapse_deps/srell>")
if(NOT jsoncons_includes STREQUAL expected_jsoncons_includes
        OR NOT srell_includes STREQUAL expected_srell_includes)
    message(FATAL_ERROR
        "Dependency include roots leaked outside the owned checkouts: "
        "jsoncons='${jsoncons_includes}', srell='${srell_includes}'")
endif()

add_executable(synapse_consumer main.cpp)
target_link_libraries(synapse_consumer PRIVATE synapse::mcp)

enable_testing()
add_test(NAME run_consumer COMMAND synapse_consumer)

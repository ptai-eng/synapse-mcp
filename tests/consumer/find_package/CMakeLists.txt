cmake_minimum_required(VERSION 3.20)
project(synapse_find_package_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Verify 0.x SameMinorVersion policy rejects a different minor version.
find_package(synapse_mcp 0.7.0 CONFIG QUIET)
if(synapse_mcp_FOUND)
    message(FATAL_ERROR "SameMinorVersion compatibility must reject 0.7.0 against installed 0.6.0")
endif()
find_package(synapse_mcp 0.5.0 CONFIG QUIET)
if(synapse_mcp_FOUND)
    message(FATAL_ERROR "SameMinorVersion compatibility must reject 0.5.0 against installed 0.6.0")
endif()

find_package(synapse_mcp 0.6.0 CONFIG REQUIRED)

if(NOT synapse_mcp_VERSION VERSION_EQUAL "0.6.0")
    message(FATAL_ERROR "Expected synapse_mcp_VERSION 0.6.0, got '${synapse_mcp_VERSION}'")
endif()
if(NOT TARGET synapse::mcp)
    message(FATAL_ERROR "find_package(synapse_mcp) must provide synapse::mcp")
endif()
get_target_property(synapse_library_type synapse::mcp TYPE)
if(NOT synapse_library_type STREQUAL "INTERFACE_LIBRARY")
    message(FATAL_ERROR "Imported synapse::mcp must be an INTERFACE_LIBRARY")
endif()
if(NOT CMAKE_CXX_STANDARD EQUAL 17)
    message(FATAL_ERROR "Finding synapse_mcp mutated the consumer's C++17 default")
endif()

add_executable(synapse_consumer ../main.cpp)
target_link_libraries(synapse_consumer PRIVATE synapse::mcp)

enable_testing()
add_test(NAME run_consumer COMMAND synapse_consumer)

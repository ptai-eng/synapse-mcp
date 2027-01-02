include(FetchContent)
include("${PROJECT_SOURCE_DIR}/cmake/DependencyProvenance.cmake")
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

synapse_resolve_local_source(_synapse_local_catch2 "Catch2" "${SYNAPSE_CATCH2_LOCAL_SOURCE}"
    catch2 catch2.tar.gz Catch2-3.4.0.tar.gz v3.4.0.tar.gz)
if(NOT "${_synapse_local_catch2}" STREQUAL "")
    if(IS_DIRECTORY "${_synapse_local_catch2}")
        if(NOT EXISTS "${_synapse_local_catch2}/CMakeLists.txt")
            message(FATAL_ERROR "Local Catch2 directory lacks CMakeLists.txt: ${_synapse_local_catch2}")
        endif()
        FetchContent_Declare(
            Catch2
            SOURCE_DIR "${_synapse_local_catch2}"
        )
    else()
        FetchContent_Declare(
            Catch2
            URL "${_synapse_local_catch2}"
        )
    endif()
else()
    FetchContent_Declare(
        Catch2
        URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.4.0.tar.gz
    )
endif()
FetchContent_MakeAvailable(Catch2)
# Compile Catch2 with at least C++17 so MSVC (which defaults to C++14) emits
# C++17+ StringMaker symbols (std::byte, std::string_view) without C++23 deprecation warnings.
target_compile_features(Catch2 PUBLIC cxx_std_17)

add_executable(synapse_tests main.cpp)
target_link_libraries(synapse_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)
catch_discover_tests(synapse_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_contract_tests contracts.cpp)
target_link_libraries(synapse_contract_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_contract_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_executor_tests owned_executor.cpp)
target_link_libraries(synapse_executor_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_executor_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_protocol_tests message_decoder.cpp)
target_link_libraries(synapse_protocol_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_protocol_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_subdirectory(schema)

if(UNIX)
    add_executable(synapse_posix_tests posix_io.cpp)
    target_link_libraries(synapse_posix_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
    catch_discover_tests(synapse_posix_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)
endif()

if(WIN32)
    add_executable(synapse_windows_tests windows_io.cpp)
    target_link_libraries(synapse_windows_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
    catch_discover_tests(synapse_windows_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)
endif()

get_target_property(_synapse_qualified_jsoncons_dir jsoncons SYNAPSE_JSONCONS_SOURCE_DIR)
get_target_property(_synapse_qualified_srell_dir synapse_srell SYNAPSE_SRELL_SOURCE_DIR)

set(_consumer_arguments
    "-DSYNAPSE_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DSYNAPSE_CONSUMER_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/consumer"
    "-DSYNAPSE_CONSUMER_GENERATOR=${CMAKE_GENERATOR}"
    "-DSYNAPSE_CONSUMER_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DSYNAPSE_CONSUMER_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
    "-DSYNAPSE_CONSUMER_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
    "-DSYNAPSE_CONSUMER_CONFIG=$<CONFIG>"
    "-DSYNAPSE_JSONCONS_LOCAL_SOURCE=${_synapse_qualified_jsoncons_dir}"
    "-DSYNAPSE_SRELL_LOCAL_SOURCE=${_synapse_qualified_srell_dir}")
add_test(NAME synapse.M1.consumer.build
    COMMAND "${CMAKE_COMMAND}" ${_consumer_arguments}
        -DSYNAPSE_CONSUMER_MODE=subdirectory
        -P "${PROJECT_SOURCE_DIR}/cmake/RunConsumer.cmake")
set_tests_properties(synapse.M1.consumer.build PROPERTIES TIMEOUT 120)
foreach(_dependency IN ITEMS nlohmann jsoncons)
    add_test(NAME synapse.M1.consumer.reject_parent_${_dependency}
        COMMAND "${CMAKE_COMMAND}" ${_consumer_arguments}
            -DSYNAPSE_CONSUMER_MODE=subdirectory
            "-DSYNAPSE_CONSUMER_PARENT_DEPENDENCY=${_dependency}"
            -P "${PROJECT_SOURCE_DIR}/cmake/RunConsumer.cmake")
    set_tests_properties(synapse.M1.consumer.reject_parent_${_dependency}
        PROPERTIES TIMEOUT 30)
endforeach()

add_test(NAME synapse.M1.consumer.find_package
    COMMAND "${CMAKE_COMMAND}" ${_consumer_arguments}
        -DSYNAPSE_CONSUMER_MODE=find_package
        -P "${PROJECT_SOURCE_DIR}/cmake/RunConsumer.cmake")
set_tests_properties(synapse.M1.consumer.find_package PROPERTIES TIMEOUT 180)

add_test(NAME synapse.M1.consumer.fetchcontent
    COMMAND "${CMAKE_COMMAND}" ${_consumer_arguments}
        -DSYNAPSE_CONSUMER_MODE=fetchcontent
        -P "${PROJECT_SOURCE_DIR}/cmake/RunConsumer.cmake")
set_tests_properties(synapse.M1.consumer.fetchcontent PROPERTIES TIMEOUT 180)

add_test(NAME synapse.M1.consumer.offline
    COMMAND "${CMAKE_COMMAND}" ${_consumer_arguments}
        -DSYNAPSE_CONSUMER_MODE=offline
        -P "${PROJECT_SOURCE_DIR}/cmake/RunConsumer.cmake")
set_tests_properties(synapse.M1.consumer.offline PROPERTIES TIMEOUT 240)

add_test(NAME synapse.schema.offline_provenance
    COMMAND "${CMAKE_COMMAND}"
        "-DSYNAPSE_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
        "-DJSONCONS_SOURCE_DIR=${_synapse_qualified_jsoncons_dir}"
        "-DSRELL_SOURCE_DIR=${_synapse_qualified_srell_dir}"
        "-DTEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
        -DTEST_MODE=offline
        -P "${PROJECT_SOURCE_DIR}/cmake/TestDependencyProvenance.cmake")
set_tests_properties(synapse.schema.offline_provenance PROPERTIES TIMEOUT 120)

add_test(NAME synapse.v040.probe.cpp23
    COMMAND "${CMAKE_COMMAND}"
        "-DSYNAPSE_PROBE_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/cpp23-probe"
        "-DSYNAPSE_PROBE_GENERATOR=${CMAKE_GENERATOR}"
        "-DSYNAPSE_PROBE_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
        "-DSYNAPSE_PROBE_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
        "-DSYNAPSE_PROBE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
        "-DSYNAPSE_PROBE_CONFIG=$<CONFIG>"
        "-DSYNAPSE_PROBE_OUTPUT_JSON=${CMAKE_CURRENT_BINARY_DIR}/cpp23-probe-result.json"
        -P "${PROJECT_SOURCE_DIR}/cmake/ProbeAppleClangCpp23.cmake")
set_tests_properties(synapse.v040.probe.cpp23 PROPERTIES TIMEOUT 60)

include("${PROJECT_SOURCE_DIR}/cmake/SchemaTestSuite.cmake")
add_executable(synapse_schema_adapter_tests schema_adapter.cpp)
target_link_libraries(synapse_schema_adapter_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
synapse_use_schema_test_suite(synapse_schema_adapter_tests)
catch_discover_tests(synapse_schema_adapter_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_stdio_tests stdio_transport.cpp)
target_link_libraries(synapse_stdio_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_stdio_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_server_tests server_lifecycle.cpp server_ownership.cpp)
target_link_libraries(synapse_server_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_server_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_tool_tests tools.cpp)
target_link_libraries(synapse_tool_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_tool_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_policy_tests server_policy.cpp)
target_link_libraries(synapse_policy_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_policy_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_resource_tests resources.cpp)
target_link_libraries(synapse_resource_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_resource_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_prompt_tests prompts.cpp)
target_link_libraries(synapse_prompt_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_prompt_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_codecs_pagination_tests codecs_and_pagination.cpp)
target_link_libraries(synapse_codecs_pagination_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_codecs_pagination_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_uri_template_tests uri_template.cpp)
target_link_libraries(synapse_uri_template_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_uri_template_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_rich_surface_tests rich_surface.cpp)
target_link_libraries(synapse_rich_surface_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_rich_surface_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_completion_tests completion.cpp)
target_link_libraries(synapse_completion_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_completion_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_pagination_tests pagination.cpp)
target_link_libraries(synapse_pagination_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_pagination_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_native_status_tests native_status.cpp)
target_link_libraries(synapse_native_status_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_native_status_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 10)

add_executable(synapse_notification_tests notifications.cpp)
target_link_libraries(synapse_notification_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_notification_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 15)

add_executable(synapse_dynamic_registry_tests dynamic_registry.cpp)
target_link_libraries(synapse_dynamic_registry_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_dynamic_registry_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 15)

add_executable(synapse_tsan_stress_tests tsan_stress.cpp)
target_link_libraries(synapse_tsan_stress_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_tsan_stress_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 60)

add_executable(synapse_executors_tests executors.cpp)
target_link_libraries(synapse_executors_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_executors_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 30)

add_executable(synapse_tool_policy_tests tool_policies.cpp)
target_link_libraries(synapse_tool_policy_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
target_compile_definitions(synapse_tool_policy_tests PRIVATE SYNAPSE_DEADLINE_TEST_HOOKS)
catch_discover_tests(synapse_tool_policy_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 30)

add_executable(synapse_observer_tests observer.cpp)
target_link_libraries(synapse_observer_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_observer_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 30)

add_executable(synapse_tsan_stress_v070_tests tsan_stress_v070.cpp)
target_link_libraries(synapse_tsan_stress_v070_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_tsan_stress_v070_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 120)

add_executable(synapse_utf8_oracle_tests utf8_oracle.cpp)
target_link_libraries(synapse_utf8_oracle_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_utf8_oracle_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 30)

add_executable(synapse_json_convert_oracle_tests json_convert_oracle.cpp)
target_link_libraries(synapse_json_convert_oracle_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_json_convert_oracle_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 60)

add_executable(synapse_frame_sink_oracle_tests frame_sink_oracle.cpp)
target_link_libraries(synapse_frame_sink_oracle_tests PRIVATE synapse::mcp Catch2::Catch2WithMain)
catch_discover_tests(synapse_frame_sink_oracle_tests TEST_PREFIX "synapse." PROPERTIES TIMEOUT 15)

if(TARGET manual_loop_server)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME synapse.v070.example.manual_loop_server
            COMMAND "${Python3_EXECUTABLE}" -c
                "import json, subprocess, sys; p = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True); reqs = [{'jsonrpc':'2.0','id':1,'method':'initialize','params':{'protocolVersion':'2025-11-25','capabilities':{},'clientInfo':{'name':'pipe','version':'1'}}}, {'jsonrpc':'2.0','method':'notifications/initialized'}, {'jsonrpc':'2.0','id':2,'method':'tools/call','params':{'name':'loop.stats','arguments':{}}}]; p.stdin.write(''.join(json.dumps(r)+'\\n' for r in reqs)); p.stdin.flush(); r1 = json.loads(p.stdout.readline()); r2 = json.loads(p.stdout.readline()); p.stdin.close(); rc = p.wait(timeout=10); assert rc == 0, f'rc={rc} err={p.stderr.read()}'; assert r1['result']['serverInfo']['version'] == '0.7.0', r1; assert int(r2['result']['content'][0]['text']) >= 1, r2"
                "$<TARGET_FILE:manual_loop_server>")
        set_tests_properties(synapse.v070.example.manual_loop_server PROPERTIES TIMEOUT 15)
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/CMakeLists.txt")
    add_subdirectory(fuzz)
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/scripts/generate_sbom.py")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME synapse.v040.sbom.validate
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/generate_sbom.py"
                --source-dir "${PROJECT_SOURCE_DIR}"
                --output-dir "${CMAKE_CURRENT_BINARY_DIR}/sbom-test"
                --format both
                --validate)
        set_tests_properties(synapse.v040.sbom.validate PROPERTIES TIMEOUT 60)
    else()
        message(STATUS "Python3 interpreter not found; skipping optional synapse.v040.sbom.validate CTest registration")
    endif()
endif()

if(SYNAPSE_MCP_BUILD_INTEROP_TESTS)
    include("${PROJECT_SOURCE_DIR}/cmake/InteropTools.cmake")
    add_executable(synapse_process_server fixtures/process_server.cpp)
    target_link_libraries(synapse_process_server PRIVATE synapse::mcp)
    foreach(_process_group IN ITEMS recover idle cooperative stop blocked cleanup gated)
        add_test(NAME synapse.M1.process.${_process_group}
            COMMAND "${SYNAPSE_INTEROP_NODE}" "${PROJECT_SOURCE_DIR}/tests/interop/process.test.mjs"
                "$<TARGET_FILE:synapse_process_server>" "$<TARGET_FILE:native_status>" "${_process_group}")
        set_tests_properties(synapse.M1.process.${_process_group} PROPERTIES TIMEOUT 30)
    endforeach()
    add_test(NAME synapse.M1.interop.client
        COMMAND "${SYNAPSE_INTEROP_NODE}" "${PROJECT_SOURCE_DIR}/tests/interop/run-client.mjs"
            "$<TARGET_FILE:native_status>" "${SYNAPSE_INTEROP_COMPILER}"
            "$<TARGET_FILE:synapse_interop_environment>" "${PROJECT_SOURCE_DIR}"
            "${PROJECT_BINARY_DIR}/evidence/interop-client.json" "${GIT_EXECUTABLE}")
    set_tests_properties(synapse.M1.interop.client PROPERTIES TIMEOUT 30)
    foreach(_group IN ITEMS evidence provenance cleanup)
        add_test(NAME synapse.M1.interop.${_group}
            COMMAND "${SYNAPSE_INTEROP_NODE}" "${PROJECT_SOURCE_DIR}/tests/interop/harness.test.mjs"
                "$<TARGET_FILE:native_status>" "${SYNAPSE_INTEROP_COMPILER}"
                "$<TARGET_FILE:synapse_interop_environment>" "${PROJECT_SOURCE_DIR}" "${GIT_EXECUTABLE}" "${_group}")
        set_tests_properties(synapse.M1.interop.${_group} PROPERTIES TIMEOUT 30)
    endforeach()
endif()

include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/DependencyProvenance.cmake")

# The test data is identified by an exact Git commit, including its remote
# fixtures. This supplies data to tests, never a runtime URI resolver.
function(synapse_use_schema_test_suite target)
    set(_suite_pin "89e83a74014617ffbe79a56d83d14d054cd11417")
    set(SYNAPSE_SCHEMA_TEST_SUITE_LOCAL_SOURCE "" CACHE PATH
        "Optional local Git repo, bare mirror, or .bundle for the pinned JSON Schema Test Suite")
    set(SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR
        "${CMAKE_BINARY_DIR}/_deps/synapse_schema_suite-src" CACHE PATH
        "Checkout of the pinned official JSON Schema Test Suite")
    find_package(Git REQUIRED QUIET)
    synapse_resolve_local_source(_local_suite "JSON Schema Test Suite"
        "${SYNAPSE_SCHEMA_TEST_SUITE_LOCAL_SOURCE}"
        json-schema-test-suite json-schema-test-suite.git json-schema-test-suite.bundle
        JSON-Schema-Test-Suite JSON-Schema-Test-Suite.git JSON-Schema-Test-Suite.bundle)
    if(NOT EXISTS "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}/.git")
        if(EXISTS "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}")
            file(GLOB _suite_entries "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}/*"
                "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}/.*")
            if(_suite_entries)
                message(FATAL_ERROR "Schema suite directory lacks verifiable Git provenance")
            endif()
        endif()
        synapse_fetch_checkout("${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}"
            "https://github.com/json-schema-org/JSON-Schema-Test-Suite.git"
            "${_suite_pin}" "${_local_suite}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
        WORKING_DIRECTORY "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}"
        RESULT_VARIABLE _result OUTPUT_VARIABLE _revision OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _result EQUAL 0 OR NOT _revision STREQUAL _suite_pin)
        message(FATAL_ERROR "JSON Schema Test Suite commit does not match ${_suite_pin}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=all
        WORKING_DIRECTORY "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}"
        RESULT_VARIABLE _result OUTPUT_VARIABLE _changes OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _result EQUAL 0 OR NOT _changes STREQUAL "")
        message(FATAL_ERROR "JSON Schema Test Suite checkout differs from its pinned content")
    endif()
    if(NOT EXISTS "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}/tests/draft2020-12/vocabulary.json"
            OR NOT EXISTS "${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}/remotes/draft2020-12/tree.json")
        message(FATAL_ERROR "Pinned schema suite is incomplete")
    endif()
    target_compile_definitions(${target} PRIVATE
        "SYNAPSE_SCHEMA_TEST_SUITE_DIR=\"${SYNAPSE_SCHEMA_TEST_SUITE_SOURCE_DIR}\"")
endfunction()

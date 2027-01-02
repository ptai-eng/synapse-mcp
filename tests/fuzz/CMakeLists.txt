cmake_minimum_required(VERSION 3.20)

set(_synapse_fuzz_targets
    stdio_framing
    message_decoder
    uri_validator
    uri_template
    cursor_codec
    notification_codec
    utf8_and_json_convert
)

foreach(_name IN LISTS _synapse_fuzz_targets)
    set(_replay_target "synapse_fuzz_replay_${_name}")
    add_executable("${_replay_target}"
        fuzz_replay_main.cpp
        "fuzz_${_name}.cpp"
    )
    target_link_libraries("${_replay_target}" PRIVATE synapse::mcp)

    add_test(NAME "synapse.fuzz.replay.${_name}"
        COMMAND "$<TARGET_FILE:${_replay_target}>"
            "${CMAKE_CURRENT_SOURCE_DIR}/corpus/${_name}"
    )
    set_tests_properties("synapse.fuzz.replay.${_name}" PROPERTIES TIMEOUT 30)
endforeach()

if(SYNAPSE_MCP_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR
            "SYNAPSE_MCP_BUILD_FUZZERS=ON requires Clang with libFuzzer (found ${CMAKE_CXX_COMPILER_ID})")
    endif()
    if(DEFINED SYNAPSE_SANITIZER AND SYNAPSE_SANITIZER STREQUAL "thread")
        message(FATAL_ERROR
            "SYNAPSE_MCP_BUILD_FUZZERS=ON is incompatible with SYNAPSE_SANITIZER=thread")
    endif()

    foreach(_name IN LISTS _synapse_fuzz_targets)
        set(_fuzz_target "synapse_fuzz_${_name}")
        add_executable("${_fuzz_target}" "fuzz_${_name}.cpp")
        target_link_libraries("${_fuzz_target}" PRIVATE synapse::mcp)
        target_compile_options("${_fuzz_target}" PRIVATE
            -fsanitize=fuzzer,address,undefined
            -fno-omit-frame-pointer
        )
        target_link_options("${_fuzz_target}" PRIVATE
            -fsanitize=fuzzer,address,undefined
            -fno-omit-frame-pointer
        )
    endforeach()
endif()

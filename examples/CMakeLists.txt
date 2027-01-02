add_executable(simple_server simple_server.cpp)
target_link_libraries(simple_server PRIVATE synapse::mcp)

option(SYNAPSE_MCP_BUILD_EXPERIMENTAL_EXAMPLES "Build experimental v0.2 Synapse MCP examples" OFF)
if(SYNAPSE_MCP_BUILD_EXPERIMENTAL_EXAMPLES)
    add_executable(simple_client simple_client.cpp)
    target_link_libraries(simple_client PRIVATE synapse::mcp)
endif()

add_executable(native_status native_status.cpp)
target_link_libraries(native_status PRIVATE synapse::mcp)

add_executable(manual_loop_server manual_loop_server.cpp)
target_link_libraries(manual_loop_server PRIVATE synapse::mcp)

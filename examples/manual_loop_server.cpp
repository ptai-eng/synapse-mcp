#include <synapse/mcp.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

namespace {

struct shutdown_observer final : synapse::server_observer {
    std::atomic<bool> closed{false};
    void on_session_closed(const synapse::session_closed_event&) noexcept override {
        closed.store(true, std::memory_order_release);
    }
};

} // namespace

int main() {
    auto exec = std::make_shared<synapse::manual_executor>(64);
    auto obs = std::make_shared<shutdown_observer>();

    synapse::stdio_transport transport;
    synapse::server_options options;
    options.executor = exec;
    options.observer = obs;
    options.enable_logging = false;

    synapse::server_info info{
        .name = "manual-loop-server",
        .version = "0.7.0",
        .title = std::string("Synapse Manual Loop Server"),
        .description = std::string("Example 60 Hz application-pumped MCP server using manual_executor")
    };

    synapse::server server(transport, info, options);
    std::uint64_t tick_count = 0;

    auto registered = server.register_tool(
        synapse::tool{
            .name = "loop.stats",
            .description = "Returns the current application loop tick counter",
            .inputSchema = {{"type", "object"}}
        },
        [&](const nlohmann::json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text(std::to_string(tick_count));
        });
    if (!registered) {
        std::cerr << "Cannot register tool: " << registered.error().message << '\n';
        return 1;
    }

    if (auto started = server.start(); !started) {
        std::cerr << "Cannot start server: " << started.error().message << '\n';
        return 1;
    }

    // Simulated 60 Hz GUI/CAD/game loop: wakes immediately when work arrives or on transport close.
    constexpr auto frame_budget = std::chrono::milliseconds{16};
    while (!obs->closed.load(std::memory_order_acquire)) {
        (void)exec->wait_for_work(frame_budget);
        ++tick_count;
        (void)exec->drain();
    }

    if (auto waited = server.wait(); !waited) {
        std::cerr << "Cannot join server: " << waited.error().message << '\n';
        return 1;
    }
    return 0;
}

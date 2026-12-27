#include <synapse/server.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct stress_transport {
    std::function<void(const json&)> message;
    std::function<void(synapse::close_reason)> closed;
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> stopped{false};
    std::atomic<std::uint64_t> sent_responses{0};
    std::atomic<std::uint64_t> sent_notifications{0};
    std::atomic<std::uint64_t> malformed_frames{0};

    std::size_t max_encoded_frame_bytes() const noexcept { return 1'048'576; }

    std::expected<void, synapse::sdk_error> start(
        decltype(message) on_message,
        decltype(closed) on_closed = {}) {
        message = std::move(on_message);
        closed = std::move(on_closed);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        if (!wire.is_object() || wire.value("jsonrpc", "") != "2.0") {
            malformed_frames.fetch_add(1, std::memory_order_relaxed);
        }
        std::lock_guard lock(mutex);
        if (!wire.contains("id") && wire.contains("method")) {
            sent_notifications.fetch_add(1, std::memory_order_relaxed);
        } else {
            sent_responses.fetch_add(1, std::memory_order_relaxed);
        }
        changed.notify_all();
        return {};
    }

    void stop() noexcept {
        if (!stopped.exchange(true) && closed) {
            closed(synapse::close_reason::requested_stop);
        }
    }

    std::expected<void, synapse::sdk_error> wait() { return {}; }
    std::expected<bool, synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }

    bool wait_for_responses(std::uint64_t target, std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, timeout, [&] {
            return sent_responses.load(std::memory_order_relaxed) >= target;
        });
    }
};

synapse::tool make_tool(std::string name) {
    return synapse::tool{
        .name = std::move(name),
        .description = "stress tool",
        .inputSchema = {{"type", "object"}}
    };
}

} // namespace

TEST_CASE("v060.tsan.concurrent_mutation_notifications_and_rpc_stress", "[v060][tsan][stress]") {
    stress_transport transport;
    std::atomic<int> active_filter_calls{0};
    std::atomic<bool> filter_overlap_detected{false};

    synapse::server_options options;
    options.max_pending_requests = 64;
    options.tool_burst = 10'000;
    options.tool_requests_per_second = 10'000.0;
    options.list_page_size = 2;
    options.enable_tools_list_changed = true;
    options.enable_resources_list_changed = true;
    options.enable_prompts_list_changed = true;
    options.enable_resource_subscriptions = true;
    options.enable_logging = true;
    options.default_log_level = synapse::log_level::debug;
    options.max_resource_subscriptions = 32;
    options.filter_output = [&](std::string_view, std::string_view text, const synapse::request_context&)
        -> std::expected<std::string, synapse::handler_error> {
        if (active_filter_calls.fetch_add(1, std::memory_order_acq_rel) != 0) {
            filter_overlap_detected.store(true, std::memory_order_relaxed);
        }
        std::string copy(text);
        active_filter_calls.fetch_sub(1, std::memory_order_acq_rel);
        return copy;
    };

    synapse::server server(transport, {.name = "tsan-stress", .version = "0.6.0"}, options);

    REQUIRE(server.register_tool(
        make_tool("work"),
        [&](const json&, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            (void)ctx.report_progress(1.0, 2.0, "halfway");
            (void)ctx.log(synapse::log_level::info, "worker", json{{"tick", 1}});
            (void)server.notify_resource_updated("app://core");
            return synapse::tool_result::from_text("ok");
        }));
    REQUIRE(server.register_resource(
        {"app://core", "Core", "", std::nullopt},
        [](const synapse::request_context&) -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_text("core-data");
        }));
    REQUIRE(server.register_resource_template(
        {"app://dyn/{id}", "Dyn", "", std::nullopt},
        [](const std::string&, const std::map<std::string, std::string>& vars, const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            const auto it = vars.find("id");
            return synapse::resource_result::from_text(it != vars.end() ? it->second : "");
        }));
    REQUIRE(server.register_prompt(
        {"core_prompt", "Core", {}},
        [](const std::map<std::string, std::string>&, const synapse::request_context&)
            -> std::expected<synapse::prompt_result, synapse::handler_error> {
            return synapse::prompt_result{.messages = {synapse::prompt_message::user_text("hi")}};
        }));
    REQUIRE(server.register_completion(
        [](const synapse::completion_request&, const synapse::request_context&)
            -> std::expected<synapse::completion_result, synapse::handler_error> {
            return synapse::completion_result{.values = {"a", "b"}, .total = 2, .has_more = false};
        }));

    REQUIRE(server.start());
    transport.message({
        {"jsonrpc", "2.0"},
        {"id", 0},
        {"method", "initialize"},
        {"params", {
            {"protocolVersion", "2025-11-25"},
            {"capabilities", json::object()},
            {"clientInfo", {{"name", "tsan-driver"}, {"version", "1"}}}
        }}
    });
    REQUIRE(transport.wait_for_responses(1, 3s));
    transport.message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

    std::atomic<bool> stop_threads{false};
    constexpr int k_iterations = 80;

    // Thread 1: dynamic tool & batch mutator
    std::thread mutator_a([&] {
        for (int i = 0; i < k_iterations && !stop_threads.load(std::memory_order_relaxed); ++i) {
            const std::string name = "dyn_tool_" + std::to_string(i % 4);
            synapse::registry_batch add;
            add.register_tool(make_tool(name), [](const json&, const synapse::request_context&)
                -> std::expected<synapse::tool_result, synapse::handler_error> {
                return synapse::tool_result::from_text("dyn");
            });
            (void)server.update_registry(std::move(add));
            (void)server.replace_tool(make_tool(name), [](const json&, const synapse::request_context&)
                -> std::expected<synapse::tool_result, synapse::handler_error> {
                return synapse::tool_result::from_text("dyn2");
            });
            (void)server.unregister_tool(name);
        }
    });

    // Thread 2: dynamic resource/template/prompt mutator (exercises subscription auto-pruning)
    std::thread mutator_b([&] {
        for (int i = 0; i < k_iterations && !stop_threads.load(std::memory_order_relaxed); ++i) {
            const std::string uri = "app://ephemeral/" + std::to_string(i % 4);
            (void)server.register_resource(
                {uri, "Eph", "", std::nullopt},
                [](const synapse::request_context&) -> std::expected<synapse::resource_result, synapse::handler_error> {
                    return synapse::resource_result::from_text("eph");
                });
            (void)server.notify_resource_updated(uri);
            (void)server.unregister_resource(uri);
        }
    });

    // Thread 3: external logger & resource-update notifier
    std::thread notifier_a([&] {
        for (int i = 0; i < k_iterations * 2 && !stop_threads.load(std::memory_order_relaxed); ++i) {
            const auto lvl = static_cast<synapse::log_level>(i % 8);
            (void)server.notify_log(lvl, "stress-logger", json{{"seq", i}, {"tag", "tsan"}});
            (void)server.notify_resource_updated("app://core");
            (void)server.notify_resource_updated("app://dyn/" + std::to_string(i % 4));
        }
    });

    // Thread 4: second concurrent external logger (proves filter_mutex_ serialization under TSan)
    std::thread notifier_b([&] {
        for (int i = 0; i < k_iterations * 2 && !stop_threads.load(std::memory_order_relaxed); ++i) {
            (void)server.notify_log(synapse::log_level::warning, "stress-logger-b", json("msg-" + std::to_string(i)));
        }
    });

    // Main/reader driver: mixes RPCs, progress tokens, subscriptions, logging/setLevel, cancels, and pings
    int next_id = 10;
    const std::array<const char*, 4> levels{"debug", "info", "warning", "error"};
    for (int i = 0; i < k_iterations; ++i) {
        transport.message({{"jsonrpc", "2.0"}, {"id", next_id++}, {"method", "tools/list"}, {"params", json::object()}});
        transport.message({{"jsonrpc", "2.0"}, {"id", next_id++}, {"method", "resources/list"}, {"params", json::object()}});
        transport.message({
            {"jsonrpc", "2.0"},
            {"id", next_id++},
            {"method", "tools/call"},
            {"params", {{"name", "work"}, {"arguments", json::object()}, {"_meta", {{"progressToken", "p-" + std::to_string(i)}}}}}
        });
        const int sub_id = next_id++;
        transport.message({
            {"jsonrpc", "2.0"},
            {"id", sub_id},
            {"method", "resources/subscribe"},
            {"params", {{"uri", (i % 2 == 0) ? "app://core" : "app://dyn/" + std::to_string(i % 4)}}}
        });
        if (i % 5 == 0) {
            transport.message({
                {"jsonrpc", "2.0"},
                {"method", "notifications/cancelled"},
                {"params", {{"requestId", sub_id}}}
            });
        }
        if (i % 3 == 0) {
            transport.message({
                {"jsonrpc", "2.0"},
                {"id", next_id++},
                {"method", "resources/unsubscribe"},
                {"params", {{"uri", "app://core"}}}
            });
        }
        transport.message({
            {"jsonrpc", "2.0"},
            {"id", next_id++},
            {"method", "logging/setLevel"},
            {"params", {{"level", levels[static_cast<std::size_t>(i) % levels.size()]}}}
        });
        transport.message({{"jsonrpc", "2.0"}, {"id", next_id++}, {"method", "ping"}, {"params", json::object()}});
    }

    // Exercise mid-load clean shutdown and join while mutators/notifiers are active.
    server.stop();
    stop_threads.store(true, std::memory_order_relaxed);
    mutator_a.join();
    mutator_b.join();
    notifier_a.join();
    notifier_b.join();

    REQUIRE(server.wait_for(5s).value_or(false));
    REQUIRE(server.wait());
    CHECK_FALSE(filter_overlap_detected.load());
    CHECK(transport.malformed_frames.load() == 0);
    CHECK(transport.sent_responses.load() >= 1);
}

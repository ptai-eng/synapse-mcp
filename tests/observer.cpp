#include <catch2/catch_test_macros.hpp>

#include <synapse/server.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct obs_transport {
    std::function<void(const json&)> on_message;
    std::function<void(synapse::close_reason)> on_closed;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<json> outbound;
    std::atomic<bool> stopped{false};

    [[nodiscard]] std::size_t max_encoded_frame_bytes() const noexcept { return 1'048'576; }

    std::expected<void, synapse::sdk_error> start(
        decltype(on_message) msg_cb,
        decltype(on_closed) close_cb = {}) {
        on_message = std::move(msg_cb);
        on_closed = std::move(close_cb);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        {
            std::lock_guard lock(mutex);
            outbound.push_back(wire);
        }
        cv.notify_all();
        return {};
    }

    void stop() noexcept {
        if (!stopped.exchange(true, std::memory_order_acq_rel) && on_closed) {
            on_closed(synapse::close_reason::requested_stop);
        }
    }

    std::expected<void, synapse::sdk_error> wait() { return {}; }
    std::expected<bool, synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }

    void send_in(const json& wire) { on_message(wire); }

    std::optional<json> wait_reply(std::int64_t id, std::chrono::milliseconds timeout = 3000ms) {
        std::unique_lock lock(mutex);
        const bool ok = cv.wait_for(lock, timeout, [&] {
            for (const auto& msg : outbound) {
                if (msg.contains("id") && msg["id"].is_number_integer() &&
                    msg["id"].get<std::int64_t>() == id) {
                    return true;
                }
            }
            return false;
        });
        if (!ok) return std::nullopt;
        for (const auto& msg : outbound) {
            if (msg.contains("id") && msg["id"].is_number_integer() &&
                msg["id"].get<std::int64_t>() == id) {
                return msg;
            }
        }
        return std::nullopt;
    }

    void initialize() {
        send_in({{"jsonrpc", "2.0"},
                 {"id", 0},
                 {"method", "initialize"},
                 {"params",
                  {{"protocolVersion", "2025-11-25"},
                   {"capabilities", json::object()},
                   {"clientInfo", {{"name", "obs-test"}, {"version", "1"}}}}}});
        REQUIRE(wait_reply(0).has_value());
        send_in({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    }
};

struct recording_observer final : synapse::server_observer {
    std::mutex mutex;
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    std::atomic<int> notifications{0};
    std::atomic<int> rejected{0};
    std::atomic<int> registry_updated{0};
    std::atomic<int> session_closed{0};
    std::vector<int> reject_codes;
    std::vector<std::string> reject_reasons;
    std::vector<std::string> notif_methods;
    std::vector<int> finish_codes;
    std::function<void(const synapse::registry_updated_event&)> on_reg_hook;
    std::function<void(const synapse::request_started_event&)> on_start_hook;
    bool throw_all = false;

    void on_request_started(const synapse::request_started_event& ev) noexcept override {
        started.fetch_add(1, std::memory_order_relaxed);
        if (on_start_hook) on_start_hook(ev);
        if (throw_all) {
            try { throw std::runtime_error("obs start"); } catch (...) {}
        }
    }
    void on_request_finished(const synapse::request_finished_event& ev) noexcept override {
        finished.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard lock(mutex);
            finish_codes.push_back(ev.error_code);
        }
    }
    void on_notification(const synapse::notification_event& ev) noexcept override {
        notifications.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(mutex);
        notif_methods.emplace_back(ev.method);
    }
    void on_admission_rejected(const synapse::admission_rejected_event& ev) noexcept override {
        rejected.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(mutex);
        reject_codes.push_back(ev.error_code);
        reject_reasons.emplace_back(ev.reason);
    }
    void on_registry_updated(const synapse::registry_updated_event& ev) noexcept override {
        registry_updated.fetch_add(1, std::memory_order_relaxed);
        if (on_reg_hook) on_reg_hook(ev);
    }
    void on_session_closed(const synapse::session_closed_event&) noexcept override {
        session_closed.fetch_add(1, std::memory_order_relaxed);
    }
};

} // namespace

TEST_CASE("v070.observer.all_six_hooks_and_one_to_one_pairing", "[v070][observer]") {
    obs_transport transport;
    auto obs = std::make_shared<recording_observer>();
    auto exec = std::make_shared<synapse::manual_executor>(1);

    synapse::server_options opts;
    opts.executor = exec;
    opts.observer = obs;
    opts.enable_tools_list_changed = true;
    opts.enable_logging = true;
    opts.default_log_level = synapse::log_level::info;
    opts.allow_tool = [](std::string_view name, const synapse::request_context&) {
        return name != "denied";
    };

    synapse::server server(transport, {.name = "obs-full", .version = "0.7.0"}, opts);
    REQUIRE(server.register_tool(
        {.name = "ok", .description = "ok", .inputSchema = {{"type", "object"}}},
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("hi");
        }));
    REQUIRE(server.register_tool(
        {.name = "denied", .description = "denied", .inputSchema = {{"type", "object"}}},
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("nope");
        }));
    REQUIRE(server.start());
    transport.initialize();

    CHECK(obs->registry_updated.load() >= 2);
    CHECK(server.notify_log(synapse::log_level::info, "test", json{{"msg", "hello"}}));

    // Queue 1 allowed call + 1 extra call that hits -32052 queue_full.
    transport.send_in({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                       {"params", {{"name", "ok"}, {"arguments", json::object()}}}});
    transport.send_in({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/call"},
                       {"params", {{"name", "ok"}, {"arguments", json::object()}}}});
    auto r2 = transport.wait_reply(2);
    REQUIRE(r2.has_value());
    CHECK(r2->at("error").at("code") == -32052);
    REQUIRE(exec->poll_one());
    REQUIRE(transport.wait_reply(1)->contains("result"));

    // Denied call triggers -32050.
    transport.send_in({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
                       {"params", {{"name", "denied"}, {"arguments", json::object()}}}});
    REQUIRE(exec->poll_one());
    CHECK(transport.wait_reply(3)->at("error").at("code") == -32050);

    // Multiple stop() calls emit on_session_closed strictly once.
    server.stop();
    server.stop();
    REQUIRE(server.wait());

    CHECK(obs->started.load() == obs->finished.load());
    CHECK(obs->started.load() == 2);
    CHECK(obs->notifications.load() >= 1);
    CHECK(obs->rejected.load() == 2);
    CHECK(obs->session_closed.load() == 1);

    std::lock_guard lock(obs->mutex);
    CHECK(std::find(obs->reject_codes.begin(), obs->reject_codes.end(), -32052) != obs->reject_codes.end());
    CHECK(std::find(obs->reject_codes.begin(), obs->reject_codes.end(), -32050) != obs->reject_codes.end());
}

TEST_CASE("v070.observer.null_fast_path_zero_clock_reads_on_non_tool", "[v070][observer][fastpath]") {
    std::atomic<int> clock_calls{0};
    obs_transport transport;
    synapse::server_options opts;
    opts.observer = nullptr;
    opts.now = [&] {
        clock_calls.fetch_add(1, std::memory_order_relaxed);
        return std::chrono::steady_clock::now();
    };
    synapse::server server(transport, {.name = "obs-null", .version = "0.7.0"}, opts);
    REQUIRE(server.start());
    transport.initialize();

    transport.send_in({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}, {"params", json::object()}});
    REQUIRE(transport.wait_reply(1).has_value());
    CHECK(clock_calls.load() == 0);

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.observer.reentrancy_and_self_wait_rejected", "[v070][observer][reentrancy]") {
    obs_transport transport;
    auto obs = std::make_shared<recording_observer>();
    synapse::server_options opts;
    opts.observer = obs;
    opts.enable_logging = true;
    opts.enable_tools_list_changed = true;
    opts.default_log_level = synapse::log_level::info;

    synapse::server server(transport, {.name = "obs-reent", .version = "0.7.0"}, opts);
    std::atomic<bool> reent_added{false};
    std::atomic<bool> self_wait_rejected{false};

    obs->on_reg_hook = [&](const synapse::registry_updated_event&) {
        if (!reent_added.exchange(true)) {
            // Re-entrant register_tool & notify_log inside on_registry_updated must not deadlock.
            auto r = server.register_tool(
                {.name = "dyn_from_obs", .description = "d", .inputSchema = {{"type", "object"}}},
                [](const json&, const synapse::request_context&)
                    -> std::expected<synapse::tool_result, synapse::handler_error> {
                    return synapse::tool_result::from_text("ok");
                });
            CHECK(r.has_value());
            (void)server.notify_log(synapse::log_level::info, "obs", json{{"k", "v"}});
        }
    };
    obs->on_start_hook = [&](const synapse::request_started_event&) {
        auto w = server.wait();
        self_wait_rejected.store(!w && w.error().code == synapse::sdk_errc::invalid_state);
    };

    REQUIRE(server.register_tool(
        {.name = "seed", .description = "seed", .inputSchema = {{"type", "object"}}},
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("ok");
        }));
    REQUIRE(server.start());
    transport.initialize();

    transport.send_in({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                       {"params", {{"name", "seed"}, {"arguments", json::object()}}}});
    REQUIRE(transport.wait_reply(1).has_value());

    CHECK(reent_added.load());
    CHECK(self_wait_rejected.load());
    server.stop();
    REQUIRE(server.wait());
}

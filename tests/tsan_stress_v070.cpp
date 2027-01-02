#include <catch2/catch_test_macros.hpp>

#include <synapse/server.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct fast_stress_transport {
    std::function<void(const json&)> on_message;
    std::function<void(synapse::close_reason)> on_closed;
    std::atomic<bool> stopped{false};
    std::atomic<std::uint64_t> sent_responses{0};
    std::atomic<std::uint64_t> sent_notifications{0};
    std::atomic<std::uint64_t> queue_full_replies{0};
    std::atomic<std::uint64_t> deadline_replies{0};
    std::atomic<std::uint64_t> ok_replies{0};
    std::atomic<std::uint64_t> other_error_replies{0};
    std::atomic<std::uint64_t> malformed{0};
    std::atomic<std::uint64_t> wait_target{0};
    std::mutex wait_mu;
    std::condition_variable wait_cv;

    [[nodiscard]] std::size_t max_encoded_frame_bytes() const noexcept { return 1'048'576; }

    std::expected<void, synapse::sdk_error> start(
        decltype(on_message) msg_cb,
        decltype(on_closed) close_cb = {}) {
        on_message = std::move(msg_cb);
        on_closed = std::move(close_cb);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        if (!wire.is_object() || !wire.contains("jsonrpc")) {
            malformed.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        if (!wire.contains("id") && wire.contains("method")) {
            sent_notifications.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        if (wire.contains("error")) {
            const int code = wire["error"].value("code", 0);
            if (code == -32052) queue_full_replies.fetch_add(1, std::memory_order_relaxed);
            else if (code == -32055) deadline_replies.fetch_add(1, std::memory_order_relaxed);
            else other_error_replies.fetch_add(1, std::memory_order_relaxed);
        } else {
            ok_replies.fetch_add(1, std::memory_order_relaxed);
        }
        const auto done = sent_responses.fetch_add(1, std::memory_order_acq_rel) + 1;
        const auto target = wait_target.load(std::memory_order_acquire);
        if (target != 0 && done >= target) {
            std::lock_guard lock(wait_mu);
            wait_cv.notify_all();
        }
        return {};
    }

    void stop() noexcept {
        if (!stopped.exchange(true, std::memory_order_acq_rel) && on_closed) {
            on_closed(synapse::close_reason::requested_stop);
        }
    }

    std::expected<void, synapse::sdk_error> wait() { return {}; }
    std::expected<bool, synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }

    bool wait_until_responses(std::uint64_t target, std::chrono::milliseconds timeout) {
        wait_target.store(target, std::memory_order_release);
        if (sent_responses.load(std::memory_order_acquire) >= target) return true;
        std::unique_lock lock(wait_mu);
        return wait_cv.wait_for(lock, timeout, [&] {
            return sent_responses.load(std::memory_order_acquire) >= target;
        });
    }
};

struct counting_observer final : synapse::server_observer {
    std::atomic<std::uint64_t> started{0};
    std::atomic<std::uint64_t> finished{0};
    std::atomic<std::uint64_t> notifications{0};
    std::atomic<std::uint64_t> rejected{0};
    std::atomic<std::uint64_t> registry_updated{0};
    std::atomic<std::uint64_t> closed{0};

    void on_request_started(const synapse::request_started_event&) noexcept override {
        started.fetch_add(1, std::memory_order_relaxed);
    }
    void on_request_finished(const synapse::request_finished_event&) noexcept override {
        finished.fetch_add(1, std::memory_order_relaxed);
    }
    void on_notification(const synapse::notification_event&) noexcept override {
        notifications.fetch_add(1, std::memory_order_relaxed);
    }
    void on_admission_rejected(const synapse::admission_rejected_event&) noexcept override {
        rejected.fetch_add(1, std::memory_order_relaxed);
    }
    void on_registry_updated(const synapse::registry_updated_event&) noexcept override {
        registry_updated.fetch_add(1, std::memory_order_relaxed);
    }
    void on_session_closed(const synapse::session_closed_event&) noexcept override {
        closed.fetch_add(1, std::memory_order_relaxed);
    }
};

synapse::tool make_tool(std::string name) {
    return synapse::tool{
        .name = std::move(name),
        .description = "tsan v0.7.0 stress",
        .inputSchema = {{"type", "object"}}
    };
}

} // namespace

TEST_CASE("v070.tsan.eight_worker_hundred_thousand_requests_stress", "[v070][tsan][stress]") {
    constexpr std::uint64_t k_total_requests = 100'000;
    constexpr std::size_t k_workers = 8;

    fast_stress_transport transport;
    auto obs = std::make_shared<counting_observer>();
    auto exec = std::make_shared<synapse::thread_pool_executor>(k_workers, 2048);

    synapse::server_options opts;
    opts.executor = exec;
    opts.observer = obs;
    opts.max_pending_requests = 2048;
    opts.tool_burst = 200'000;
    opts.tool_requests_per_second = 1'000'000.0;
    opts.enable_tools_list_changed = true;
    opts.enable_logging = true;
    opts.default_log_level = synapse::log_level::info;

    synapse::server server(transport, {.name = "tsan-v070", .version = "0.7.0"}, opts);

    std::atomic<int> active_exclusive{0};
    std::atomic<int> active_concurrent{0};
    std::atomic<bool> overlap_violation{false};
    std::atomic<std::uint64_t> excl_runs{0};
    std::atomic<std::uint64_t> conc_runs{0};

    REQUIRE(server.register_tool(
        make_tool("conc"),
        [&](const json&, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            if (active_exclusive.load(std::memory_order_acquire) != 0) {
                overlap_violation.store(true, std::memory_order_relaxed);
            }
            active_concurrent.fetch_add(1, std::memory_order_acq_rel);
            conc_runs.fetch_add(1, std::memory_order_relaxed);
            if (ctx.stop_requested()) {
                active_concurrent.fetch_sub(1, std::memory_order_acq_rel);
                return std::unexpected(synapse::handler_error{"cancelled"});
            }
            active_concurrent.fetch_sub(1, std::memory_order_acq_rel);
            return synapse::tool_result::from_text("c");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent,
                             .max_concurrency = k_workers,
                             .deadline = 10'000ms}));

    REQUIRE(server.register_tool(
        make_tool("excl"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            if (active_exclusive.fetch_add(1, std::memory_order_acq_rel) != 0 ||
                active_concurrent.load(std::memory_order_acquire) != 0) {
                overlap_violation.store(true, std::memory_order_relaxed);
            }
            excl_runs.fetch_add(1, std::memory_order_relaxed);
            active_exclusive.fetch_sub(1, std::memory_order_acq_rel);
            return synapse::tool_result::from_text("e");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::exclusive}));

    REQUIRE(server.register_tool(
        make_tool("swap"),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("s");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent}));

    REQUIRE(server.start());
    transport.on_message({{"jsonrpc", "2.0"},
                          {"id", 0},
                          {"method", "initialize"},
                          {"params",
                           {{"protocolVersion", "2025-11-25"},
                            {"capabilities", json::object()},
                            {"clientInfo", {{"name", "tsan-v070-client"}, {"version", "1"}}}}}});
    REQUIRE(transport.wait_until_responses(1, 5000ms));
    transport.on_message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

    std::atomic<bool> stop_mutator{false};
    std::jthread mutator([&] {
        bool toggle = false;
        for (int i = 0; i < 64 && !stop_mutator.load(std::memory_order_acquire); ++i) {
            toggle = !toggle;
            (void)server.replace_tool(
                make_tool("swap"),
                [](const json&, const synapse::request_context&)
                    -> std::expected<synapse::tool_result, synapse::handler_error> {
                    return synapse::tool_result::from_text("s");
                },
                synapse::tool_policy{.concurrency = toggle
                                         ? synapse::tool_concurrency::exclusive
                                         : synapse::tool_concurrency::concurrent});
            (void)server.notify_log(synapse::log_level::info, "stress", json{{"i", i}});
            std::this_thread::yield();
        }
    });

    std::uint64_t cancel_sent = 0;
    for (std::uint64_t i = 1; i <= k_total_requests; ++i) {
        const char* name = (i % 20 == 0) ? "excl" : ((i % 7 == 0) ? "swap" : "conc");
        transport.on_message({{"jsonrpc", "2.0"},
                              {"id", i},
                              {"method", "tools/call"},
                              {"params", {{"name", name}, {"arguments", json::object()}}}});
        if (i % 10 == 0) {
            ++cancel_sent;
            transport.on_message({{"jsonrpc", "2.0"},
                                  {"method", "notifications/cancelled"},
                                  {"params", {{"requestId", i}}}});
        }
    }

    // Drain until executor queue empties (at most 60s even under heavy TSan overhead).
    const auto drain_deadline = std::chrono::steady_clock::now() + 60s;
    while (exec->pending_count() > 0 && std::chrono::steady_clock::now() < drain_deadline) {
        std::this_thread::sleep_for(5ms);
    }
    // Wait briefly for in-flight workers to emit final replies (un-cancelled requests >= total - cancel_sent).
    (void)transport.wait_until_responses(1 + (k_total_requests - cancel_sent), 30s);

    stop_mutator.store(true, std::memory_order_release);
    mutator.join();

    server.stop();
    REQUIRE(server.wait());

    CHECK(transport.malformed.load() == 0);
    CHECK_FALSE(overlap_violation.load());
    CHECK(excl_runs.load() > 0);
    CHECK(conc_runs.load() > 0);
    CHECK(obs->started.load() == obs->finished.load());
    CHECK(obs->closed.load() == 1);
    CHECK(obs->registry_updated.load() >= 3);
    CHECK(transport.other_error_replies.load() == 0);
    // Exact conservation: every non-cancelled request either replied or was dropped only if cancelled.
    const std::uint64_t total_replies = transport.sent_responses.load() - 1; // minus initialize
    CHECK(total_replies >= (k_total_requests - cancel_sent));
    CHECK(total_replies <= k_total_requests);
}

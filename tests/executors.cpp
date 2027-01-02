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
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct mock_transport {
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

    std::optional<json> find_reply(std::int64_t id) {
        std::lock_guard lock(mutex);
        for (const auto& msg : outbound) {
            if (msg.contains("id") && msg["id"].is_number_integer() &&
                msg["id"].get<std::int64_t>() == id) {
                return msg;
            }
        }
        return std::nullopt;
    }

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

    std::size_t wait_count(std::size_t target, std::chrono::milliseconds timeout = 3000ms) {
        std::unique_lock lock(mutex);
        cv.wait_for(lock, timeout, [&] { return outbound.size() >= target; });
        return outbound.size();
    }

    void initialize() {
        send_in({{"jsonrpc", "2.0"},
                 {"id", 0},
                 {"method", "initialize"},
                 {"params",
                  {{"protocolVersion", "2025-11-25"},
                   {"capabilities", json::object()},
                   {"clientInfo", {{"name", "exec-test"}, {"version", "1"}}}}}});
        REQUIRE(wait_reply(0).has_value());
        send_in({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    }
};

json call_tool_msg(std::int64_t id, const std::string& name, json args = json::object()) {
    return {{"jsonrpc", "2.0"},
            {"id", id},
            {"method", "tools/call"},
            {"params", {{"name", name}, {"arguments", std::move(args)}}}};
}

synapse::tool make_tool(std::string name) {
    return synapse::tool{
        .name = std::move(name),
        .description = "executor test tool",
        .inputSchema = {{"type", "object"}}
    };
}

} // namespace

TEST_CASE("v070.executor.manual_poll_drain_and_wait_for_work", "[v070][executor][manual]") {
    mock_transport transport;
    auto exec = std::make_shared<synapse::manual_executor>(8);
    synapse::server_options opts;
    opts.executor = exec;
    opts.tool_burst = 100;
    opts.tool_requests_per_second = 100.0;

    synapse::server server(transport, {.name = "manual-test", .version = "0.7.0"}, opts);
    std::atomic<int> calls{0};
    REQUIRE(server.register_tool(
        make_tool("echo"),
        [&](const json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            calls.fetch_add(1, std::memory_order_relaxed);
            return synapse::tool_result::from_text(args.value("v", "ok"));
        }));
    REQUIRE(server.start());
    transport.initialize();

    CHECK(exec->pending_count() == 0);
    CHECK_FALSE(exec->poll_one());
    CHECK_FALSE(exec->wait_for_work(5ms));

    // Queue 3 calls without executing them until pumped.
    transport.send_in(call_tool_msg(1, "echo", {{"v", "a"}}));
    transport.send_in(call_tool_msg(2, "echo", {{"v", "b"}}));
    transport.send_in(call_tool_msg(3, "echo", {{"v", "c"}}));
    CHECK(exec->pending_count() == 3);
    CHECK(calls.load() == 0);
    CHECK(exec->wait_for_work(50ms));

    REQUIRE(exec->poll_one());
    CHECK(calls.load() == 1);
    CHECK(exec->pending_count() == 2);
    REQUIRE(transport.find_reply(1).has_value());
    CHECK_FALSE(transport.find_reply(2).has_value());

    CHECK(exec->drain() == 2);
    CHECK(calls.load() == 3);
    CHECK(exec->pending_count() == 0);
    CHECK(transport.find_reply(2)->at("result").at("content")[0].at("text") == "b");
    CHECK(transport.find_reply(3)->at("result").at("content")[0].at("text") == "c");

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.executor.manual_unpumped_destructor_does_not_hang", "[v070][executor][manual]") {
    mock_transport transport;
    auto exec = std::make_shared<synapse::manual_executor>(8);
    synapse::server_options opts;
    opts.executor = exec;
    {
        synapse::server server(transport, {.name = "unpumped", .version = "0.7.0"}, opts);
        std::atomic<int> calls{0};
        REQUIRE(server.register_tool(
            make_tool("never"),
            [&](const json&, const synapse::request_context&)
                -> std::expected<synapse::tool_result, synapse::handler_error> {
                calls.fetch_add(1, std::memory_order_relaxed);
                return synapse::tool_result::from_text("should-not-run");
            }));
        REQUIRE(server.start());
        transport.initialize();
        transport.send_in(call_tool_msg(1, "never"));
        transport.send_in(call_tool_msg(2, "never"));
        REQUIRE(exec->pending_count() == 2);
        // Destroy server without ever calling poll_one()/drain().
    }
    CHECK(exec->pending_count() == 0);
}

TEST_CASE("v070.executor.manual_self_wait_rejected", "[v070][executor][manual]") {
    mock_transport transport;
    auto exec = std::make_shared<synapse::manual_executor>(8);
    synapse::server_options opts;
    opts.executor = exec;
    synapse::server server(transport, {.name = "manual-self-wait", .version = "0.7.0"}, opts);

    std::atomic<bool> saw_invalid_state{false};
    REQUIRE(server.register_tool(
        make_tool("self_wait"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            auto r = server.wait();
            saw_invalid_state.store(!r && r.error().code == synapse::sdk_errc::invalid_state);
            return synapse::tool_result::from_text("done");
        }));
    REQUIRE(server.start());
    transport.initialize();
    transport.send_in(call_tool_msg(1, "self_wait"));
    REQUIRE(exec->poll_one());
    CHECK(saw_invalid_state.load());
    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.executor.manual_replace_concurrent_to_exclusive_never_drops", "[v070][executor][manual]") {
    mock_transport transport;
    auto exec = std::make_shared<synapse::manual_executor>(8);
    synapse::server_options opts;
    opts.executor = exec;
    synapse::server server(transport, {.name = "manual-promote", .version = "0.7.0"}, opts);

    REQUIRE(server.register_tool(
        make_tool("t"),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("v1");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent}));
    REQUIRE(server.start());
    transport.initialize();

    transport.send_in(call_tool_msg(1, "t"));
    REQUIRE(exec->pending_count() == 1);

    // Promote queued tool from concurrent -> exclusive on a non-concurrent executor.
    REQUIRE(server.replace_tool(
        make_tool("t"),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("v2");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::exclusive}));

    REQUIRE(exec->poll_one());
    auto reply = transport.find_reply(1);
    REQUIRE(reply.has_value());
    CHECK(reply->at("result").at("content")[0].at("text") == "v2");

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.executor.validation_and_single_use_binding", "[v070][executor][validation]") {
    SECTION("thread_pool invalid worker_count and max_pending") {
        for (const auto& [workers, pending] : std::vector<std::pair<std::size_t, std::size_t>>{
                 {0, 8}, {257, 8}, {2, 0}}) {
            mock_transport transport;
            synapse::server_options opts;
            opts.executor = std::make_shared<synapse::thread_pool_executor>(workers, pending);
            synapse::server server(transport, {.name = "bad-pool", .version = "0.7.0"}, opts);
            auto res = server.start();
            REQUIRE_FALSE(res);
            CHECK(res.error().code == synapse::sdk_errc::invalid_state);
        }
    }

    SECTION("manual_executor invalid max_pending") {
        mock_transport transport;
        synapse::server_options opts;
        opts.executor = std::make_shared<synapse::manual_executor>(0);
        synapse::server server(transport, {.name = "bad-manual", .version = "0.7.0"}, opts);
        auto res = server.start();
        REQUIRE_FALSE(res);
        CHECK(res.error().code == synapse::sdk_errc::invalid_state);
    }

    SECTION("executor double-bind rejected and non-reusable after stop") {
        auto shared_exec = std::make_shared<synapse::thread_pool_executor>(2, 16);
        mock_transport t1;
        synapse::server_options opts;
        opts.executor = shared_exec;
        synapse::server s1(t1, {.name = "s1", .version = "0.7.0"}, opts);
        REQUIRE(s1.start());

        mock_transport t2;
        synapse::server s2(t2, {.name = "s2", .version = "0.7.0"}, opts);
        auto second = s2.start();
        REQUIRE_FALSE(second);
        CHECK(second.error().code == synapse::sdk_errc::invalid_state);

        s1.stop();
        REQUIRE(s1.wait());

        mock_transport t3;
        synapse::server s3(t3, {.name = "s3", .version = "0.7.0"}, opts);
        auto reuse = s3.start();
        REQUIRE_FALSE(reuse);
        CHECK(reuse.error().code == synapse::sdk_errc::invalid_state);
    }
}

TEST_CASE("v070.executor.thread_pool_concurrent_and_fifo_exclusive_barrier", "[v070][executor][pool]") {
    mock_transport transport;
    auto exec = std::make_shared<synapse::thread_pool_executor>(4, 32);
    synapse::server_options opts;
    opts.executor = exec;
    opts.tool_burst = 100;
    opts.tool_requests_per_second = 100.0;
    synapse::server server(transport, {.name = "pool-barrier", .version = "0.7.0"}, opts);

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    int arrived_conc = 0;
    bool release_conc = false;
    std::atomic<int> active_conc{0};
    std::atomic<int> max_conc{0};
    std::atomic<int> active_excl{0};
    std::atomic<bool> overlap_violation{false};
    std::vector<int> finish_order;
    std::mutex order_mu;

    auto record_conc_enter = [&] {
        if (active_excl.load(std::memory_order_acquire) != 0) {
            overlap_violation.store(true, std::memory_order_relaxed);
        }
        const int now = active_conc.fetch_add(1, std::memory_order_acq_rel) + 1;
        int prev = max_conc.load(std::memory_order_relaxed);
        while (now > prev && !max_conc.compare_exchange_weak(prev, now)) {}
    };

    REQUIRE(server.register_tool(
        make_tool("conc"),
        [&](const json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const int id = args.at("id").get<int>();
            record_conc_enter();
            if (id <= 2) {
                std::unique_lock lock(gate_mu);
                ++arrived_conc;
                gate_cv.notify_all();
                gate_cv.wait(lock, [&] { return release_conc; });
            }
            {
                std::lock_guard lock(order_mu);
                finish_order.push_back(id);
            }
            active_conc.fetch_sub(1, std::memory_order_acq_rel);
            return synapse::tool_result::from_text("c");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent}));

    REQUIRE(server.register_tool(
        make_tool("excl"),
        [&](const json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const int id = args.at("id").get<int>();
            if (active_excl.fetch_add(1, std::memory_order_acq_rel) != 0 ||
                active_conc.load(std::memory_order_acquire) != 0) {
                overlap_violation.store(true, std::memory_order_relaxed);
            }
            {
                std::lock_guard lock(order_mu);
                finish_order.push_back(id);
            }
            active_excl.fetch_sub(1, std::memory_order_acq_rel);
            return synapse::tool_result::from_text("e");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::exclusive}));

    REQUIRE(server.start());
    transport.initialize();

    // Launch two concurrent calls that block on each other's arrival (proves real parallelism).
    transport.send_in(call_tool_msg(1, "conc", {{"id", 1}}));
    transport.send_in(call_tool_msg(2, "conc", {{"id", 2}}));
    {
        std::unique_lock lock(gate_mu);
        REQUIRE(gate_cv.wait_for(lock, 3000ms, [&] { return arrived_conc == 2; }));
    }
    CHECK(max_conc.load() >= 2);

    // Enqueue exclusive barrier (#3) followed by concurrent (#4).
    // FIFO head-of-line barrier must run #3 BEFORE #4 (no writer starvation).
    transport.send_in(call_tool_msg(3, "excl", {{"id", 3}}));
    transport.send_in(call_tool_msg(4, "conc", {{"id", 4}}));
    std::this_thread::sleep_for(20ms);
    CHECK_FALSE(transport.find_reply(3).has_value());
    CHECK_FALSE(transport.find_reply(4).has_value());

    {
        std::lock_guard lock(gate_mu);
        release_conc = true;
    }
    gate_cv.notify_all();

    REQUIRE(transport.wait_reply(1).has_value());
    REQUIRE(transport.wait_reply(2).has_value());
    REQUIRE(transport.wait_reply(3).has_value());
    REQUIRE(transport.wait_reply(4).has_value());
    CHECK_FALSE(overlap_violation.load());

    {
        std::lock_guard lock(order_mu);
        REQUIRE(finish_order.size() == 4);
        CHECK(finish_order[2] == 3);
        CHECK(finish_order[3] == 4);
    }

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.executor.thread_pool_stop_from_worker_and_self_wait", "[v070][executor][pool]") {
    mock_transport transport;
    auto exec = std::make_shared<synapse::thread_pool_executor>(4, 16);
    synapse::server_options opts;
    opts.executor = exec;
    synapse::server server(transport, {.name = "pool-stop-worker", .version = "0.7.0"}, opts);

    std::atomic<bool> self_wait_rejected{false};
    REQUIRE(server.register_tool(
        make_tool("stopper"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            // Calling stop() from a pool worker must never join() or std::terminate.
            server.stop();
            auto w = server.wait();
            self_wait_rejected.store(!w && w.error().code == synapse::sdk_errc::invalid_state);
            return synapse::tool_result::from_text("stopping");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent}));

    REQUIRE(server.start());
    transport.initialize();
    transport.send_in(call_tool_msg(1, "stopper"));
    REQUIRE(server.wait());
    CHECK(self_wait_rejected.load());
}

TEST_CASE("v070.executor.thread_pool_dynamic_lane_promotion_and_unregister", "[v070][executor][pool]") {
    mock_transport transport;
    auto exec = std::make_shared<synapse::thread_pool_executor>(4, 32);
    synapse::server_options opts;
    opts.executor = exec;
    opts.tool_burst = 100;
    opts.tool_requests_per_second = 100.0;
    synapse::server server(transport, {.name = "pool-promote", .version = "0.7.0"}, opts);

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool blocker_entered = false;
    bool release_blocker = false;
    std::atomic<int> active_swap_excl{0};
    std::atomic<int> active_blocker{0};
    std::atomic<bool> overlap_detected{false};

    REQUIRE(server.register_tool(
        make_tool("blocker"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            active_blocker.fetch_add(1, std::memory_order_acq_rel);
            {
                std::unique_lock lock(gate_mu);
                blocker_entered = true;
                gate_cv.notify_all();
                gate_cv.wait(lock, [&] { return release_blocker; });
            }
            active_blocker.fetch_sub(1, std::memory_order_acq_rel);
            return synapse::tool_result::from_text("unblocked");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::exclusive}));

    REQUIRE(server.register_tool(
        make_tool("swap"),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("v1-conc");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent}));

    REQUIRE(server.register_tool(
        make_tool("vanish"),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("should-not-run");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent}));

    REQUIRE(server.start());
    transport.initialize();

    // Hold the pool on an exclusive blocker so subsequent requests queue up.
    transport.send_in(call_tool_msg(1, "blocker"));
    {
        std::unique_lock lock(gate_mu);
        REQUIRE(gate_cv.wait_for(lock, 3000ms, [&] { return blocker_entered; }));
    }

    // Queue concurrent calls to "swap" and "vanish", then mutate before release.
    transport.send_in(call_tool_msg(2, "swap"));
    transport.send_in(call_tool_msg(3, "swap"));
    transport.send_in(call_tool_msg(4, "vanish"));

    // Promote "swap" from concurrent -> exclusive while queued.
    REQUIRE(server.replace_tool(
        make_tool("swap"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            if (active_swap_excl.fetch_add(1, std::memory_order_acq_rel) != 0 ||
                active_blocker.load(std::memory_order_acquire) != 0) {
                overlap_detected.store(true, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(15ms);
            active_swap_excl.fetch_sub(1, std::memory_order_acq_rel);
            return synapse::tool_result::from_text("v2-excl");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::exclusive}));
    REQUIRE(server.unregister_tool("vanish"));

    {
        std::lock_guard lock(gate_mu);
        release_blocker = true;
    }
    gate_cv.notify_all();

    auto r2 = transport.wait_reply(2);
    auto r3 = transport.wait_reply(3);
    auto r4 = transport.wait_reply(4);
    REQUIRE(r2.has_value());
    REQUIRE(r3.has_value());
    REQUIRE(r4.has_value());
    CHECK(r2->at("result").at("content")[0].at("text") == "v2-excl");
    CHECK(r3->at("result").at("content")[0].at("text") == "v2-excl");
    CHECK(r4->at("error").at("code") == -32602);
    CHECK_FALSE(overlap_detected.load());

    // Now test exclusive -> concurrent replacement while queued.
    {
        std::lock_guard lock(gate_mu);
        blocker_entered = false;
        release_blocker = false;
    }
    transport.send_in(call_tool_msg(5, "blocker"));
    {
        std::unique_lock lock(gate_mu);
        REQUIRE(gate_cv.wait_for(lock, 3000ms, [&] { return blocker_entered; }));
    }
    transport.send_in(call_tool_msg(6, "swap"));
    REQUIRE(server.replace_tool(
        make_tool("swap"),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("v3-conc");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent}));
    {
        std::lock_guard lock(gate_mu);
        release_blocker = true;
    }
    gate_cv.notify_all();
    auto r6 = transport.wait_reply(6);
    REQUIRE(r6.has_value());
    CHECK(r6->at("result").at("content")[0].at("text") == "v3-conc");

    server.stop();
    REQUIRE(server.wait());
}

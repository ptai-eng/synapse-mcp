#include <catch2/catch_test_macros.hpp>

#include <synapse/server.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct policy_transport {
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
                   {"clientInfo", {{"name", "policy-test"}, {"version", "1"}}}}}});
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
        .description = "policy test tool",
        .inputSchema = {{"type", "object"}}
    };
}

} // namespace

TEST_CASE("v070.policy.registration_validation_fail_closed", "[v070][policy][validation]") {
    policy_transport transport;
    synapse::server server(transport);
    auto noop = [](const json&, const synapse::request_context&)
        -> std::expected<synapse::tool_result, synapse::handler_error> {
        return synapse::tool_result::from_text("ok");
    };

    CHECK_FALSE(server.register_tool(make_tool("z1"), noop, synapse::tool_policy{.max_concurrency = 0}));
    CHECK_FALSE(server.register_tool(make_tool("z2"), noop,
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::exclusive, .max_concurrency = 2}));
    CHECK_FALSE(server.register_tool(make_tool("z3"), noop, synapse::tool_policy{.deadline = 0ms}));
    CHECK_FALSE(server.register_tool(make_tool("z4"), noop, synapse::tool_policy{.deadline = -5ms}));
    CHECK_FALSE(server.register_tool(make_tool("z5"), noop,
        synapse::tool_policy{.rate_limit = synapse::tool_rate_limit{.burst = 0, .requests_per_second = 1.0}}));
    CHECK_FALSE(server.register_tool(make_tool("z6"), noop,
        synapse::tool_policy{.rate_limit = synapse::tool_rate_limit{.burst = 1, .requests_per_second = 0.0}}));
    CHECK_FALSE(server.register_tool(make_tool("z7"), noop,
        synapse::tool_policy{.rate_limit = synapse::tool_rate_limit{.burst = 1, .requests_per_second = std::numeric_limits<double>::infinity()}}));
    CHECK_FALSE(server.register_tool(make_tool("z8"), noop,
        synapse::tool_policy{.rate_limit = synapse::tool_rate_limit{.burst = 1, .requests_per_second = std::numeric_limits<double>::quiet_NaN()}}));

    // default_tool_deadline <= 0 rejected at start().
    policy_transport t2;
    synapse::server_options bad_opts;
    bad_opts.default_tool_deadline = 0ms;
    synapse::server s2(t2, {.name = "bad-dl", .version = "0.7.0"}, bad_opts);
    auto r = s2.start();
    REQUIRE_FALSE(r);
    CHECK(r.error().code == synapse::sdk_errc::invalid_state);
}

TEST_CASE("v070.policy.concurrency_limit_does_not_burn_rate_tokens", "[v070][policy][concurrency]") {
    policy_transport transport;
    synapse::server_options opts;
    opts.executor = std::make_shared<synapse::thread_pool_executor>(4, 32);
    opts.tool_burst = 2;
    opts.tool_requests_per_second = 0.001; // effectively no refill during test
    synapse::server server(transport, {.name = "conc-cap", .version = "0.7.0"}, opts);

    std::mutex mu;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;

    REQUIRE(server.register_tool(
        make_tool("capped"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            {
                std::unique_lock lock(mu);
                entered = true;
                cv.notify_all();
                cv.wait(lock, [&] { return release; });
            }
            return synapse::tool_result::from_text("ok");
        },
        synapse::tool_policy{
            .concurrency = synapse::tool_concurrency::concurrent,
            .max_concurrency = 1,
            .rate_limit = synapse::tool_rate_limit{.burst = 2, .requests_per_second = 0.001}
        }));

    REQUIRE(server.start());
    transport.initialize();

    transport.send_in(call_tool_msg(1, "capped"));
    {
        std::unique_lock lock(mu);
        REQUIRE(cv.wait_for(lock, 3000ms, [&] { return entered; }));
    }

    // Second call hits -32054 concurrency_limit and must NOT burn either global or tool token.
    transport.send_in(call_tool_msg(2, "capped"));
    auto r2 = transport.wait_reply(2);
    REQUIRE(r2.has_value());
    CHECK(r2->at("error").at("code") == -32054);
    CHECK(r2->at("error").at("data").at("reason") == "concurrency_limit");

    {
        std::lock_guard lock(mu);
        release = true;
    }
    cv.notify_all();
    auto r1 = transport.wait_reply(1);
    REQUIRE(r1.has_value());
    CHECK(r1->contains("result"));

    // Remaining 2nd token must still be available (1 success, then 3rd hits -32051).
    transport.send_in(call_tool_msg(3, "capped"));
    auto r3 = transport.wait_reply(3);
    REQUIRE(r3.has_value());
    CHECK(r3->contains("result"));

    transport.send_in(call_tool_msg(4, "capped"));
    auto r4 = transport.wait_reply(4);
    REQUIRE(r4.has_value());
    CHECK(r4->at("error").at("code") == -32051);
    CHECK(r4->at("error").at("data").at("reason") == "rate_limited");

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.policy.atomic_dual_token_bucket_scopes", "[v070][policy][ratelimit]") {
    policy_transport transport;
    std::atomic<std::int64_t> fake_ms{1000};
    synapse::server_options opts;
    opts.tool_burst = 2;
    opts.tool_requests_per_second = 0.001;
    opts.now = [&] {
        return std::chrono::steady_clock::time_point{} + std::chrono::milliseconds(fake_ms.load());
    };
    synapse::server server(transport, {.name = "dual-bucket", .version = "0.7.0"}, opts);

    auto ok_fn = [](const json&, const synapse::request_context&)
        -> std::expected<synapse::tool_result, synapse::handler_error> {
        return synapse::tool_result::from_text("ok");
    };
    REQUIRE(server.register_tool(make_tool("tight"), ok_fn,
        synapse::tool_policy{.rate_limit = synapse::tool_rate_limit{.burst = 1, .requests_per_second = 0.001}}));
    REQUIRE(server.register_tool(make_tool("wide"), ok_fn));

    REQUIRE(server.start());
    transport.initialize();

    // Call 1 consumes 1 global (1 left) and 1 tight (0 left).
    transport.send_in(call_tool_msg(1, "tight"));
    REQUIRE(transport.wait_reply(1)->contains("result"));

    // Call 2 fails on tool bucket -> MUST NOT drain remaining global token.
    transport.send_in(call_tool_msg(2, "tight"));
    auto r2 = transport.wait_reply(2);
    REQUIRE(r2.has_value());
    CHECK(r2->at("error").at("code") == -32051);
    CHECK(r2->at("error").at("data").at("scope") == "tool");

    // Remaining global token lets "wide" succeed once.
    transport.send_in(call_tool_msg(3, "wide"));
    REQUIRE(transport.wait_reply(3)->contains("result"));

    // Now global bucket is empty.
    transport.send_in(call_tool_msg(4, "wide"));
    auto r4 = transport.wait_reply(4);
    REQUIRE(r4.has_value());
    CHECK(r4->at("error").at("code") == -32051);
    CHECK(r4->at("error").at("data").at("scope") == "global");

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.policy.allow_tool_inactive_sinks_and_exception_handling", "[v070][policy][allow]") {
    policy_transport transport;
    std::atomic<bool> saw_active_sink{false};
    std::atomic<bool> throw_now{false};
    synapse::server_options opts;
    opts.enable_logging = true;
    opts.allow_tool = [&](std::string_view name, const synapse::request_context& ctx) {
        if (ctx.sinks.active() || ctx.can_report_progress() || ctx.can_log() ||
            ctx.report_progress(0.5, 1.0, "nope") ||
            ctx.log(synapse::log_level::info, "allow", json{{"k", 1}})) {
            saw_active_sink.store(true);
        }
        if (throw_now.load()) throw std::runtime_error("boom");
        return name != "blocked";
    };
    synapse::server server(transport, {.name = "allow-test", .version = "0.7.0"}, opts);

    auto ok_fn = [](const json&, const synapse::request_context&)
        -> std::expected<synapse::tool_result, synapse::handler_error> {
        return synapse::tool_result::from_text("ok");
    };
    REQUIRE(server.register_tool(make_tool("ok"), ok_fn));
    REQUIRE(server.register_tool(make_tool("blocked"), ok_fn));
    REQUIRE(server.start());
    transport.initialize();

    transport.send_in({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                       {"params", {{"name", "ok"}, {"arguments", json::object()}, {"_meta", {{"progressToken", "p1"}}}}}});
    REQUIRE(transport.wait_reply(1)->contains("result"));
    CHECK_FALSE(saw_active_sink.load());

    transport.send_in(call_tool_msg(2, "blocked"));
    auto r2 = transport.wait_reply(2);
    REQUIRE(r2.has_value());
    CHECK(r2->at("error").at("code") == -32050);
    CHECK(r2->at("error").at("data").at("reason") == "access_denied");

    // Exception escaping allow_tool maps cleanly to -32603 Internal error.
    throw_now.store(true);
    transport.send_in(call_tool_msg(3, "ok"));
    auto r3 = transport.wait_reply(3);
    REQUIRE(r3.has_value());
    CHECK(r3->at("error").at("code") == -32603);

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.policy.deterministic_deadline_and_cancel_precedence", "[v070][policy][deadline]") {
    policy_transport transport;
    // Anchor fake clock at steady_clock::now() so deadline_exceeded() aligns too.
    const auto base = std::chrono::steady_clock::now();
    std::atomic<std::int64_t> offset_ms{0};
    std::atomic<std::int64_t> clock_reads{0};
    auto exec = std::make_shared<synapse::manual_executor>(16);

    synapse::server_options opts;
    opts.executor = exec;
    opts.default_tool_deadline = 1000ms;
    opts.now = [&] {
        clock_reads.fetch_add(1, std::memory_order_release);
        return base + std::chrono::milliseconds(offset_ms.load(std::memory_order_acquire));
    };
    synapse::server server(transport, {.name = "deadline-test", .version = "0.7.0"}, opts);

    std::atomic<int> invoked{0};
    REQUIRE(server.register_tool(
        make_tool("queued_expire"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            invoked.fetch_add(1, std::memory_order_relaxed);
            return synapse::tool_result::from_text("too-late");
        }));

    auto wake_deadline = [](synapse::server& srv) noexcept {
#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
        synapse::detail::deadline_test_access::wake(srv);
#else
        (void)srv;
#endif
    };

    std::atomic<bool> saw_stop{false};
    std::atomic<bool> saw_deadline_exceeded{false};
    REQUIRE(server.register_tool(
        make_tool("in_flight"),
        [&](const json&, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            offset_ms.store(10'000, std::memory_order_release);
            wake_deadline(server);
            const auto wait_until = std::chrono::steady_clock::now() + 2000ms;
            while (!ctx.stop_requested() && std::chrono::steady_clock::now() < wait_until) {
                std::this_thread::yield();
            }
            saw_stop.store(ctx.stop_requested());
            saw_deadline_exceeded.store(ctx.deadline_exceeded());
            return synapse::tool_result::from_text("late");
        },
        synapse::tool_policy{.deadline = 5000ms}));

    REQUIRE(server.start());
    transport.initialize();

    // 1. Queued request expires before manual_executor pumps -> handler skipped, -32055 emitted.
    transport.send_in(call_tool_msg(1, "queued_expire"));
    // Wait until timer thread has observed the newly scheduled entry at least once,
    // then advance fake clock past deadline and wake it deterministically.
    const auto reads_before = clock_reads.load(std::memory_order_acquire);
    offset_ms.store(2000, std::memory_order_release);
#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
    synapse::detail::deadline_test_access::wake(server);
#endif
    const auto sync_until = std::chrono::steady_clock::now() + 2000ms;
    while (clock_reads.load(std::memory_order_acquire) <= reads_before &&
           std::chrono::steady_clock::now() < sync_until) {
        std::this_thread::yield();
    }
    // Give the timer thread one scheduling quantum to store timed_out after returning from now().
    std::this_thread::yield();
    REQUIRE(exec->poll_one());
    auto r1 = transport.wait_reply(1);
    REQUIRE(r1.has_value());
    CHECK(r1->at("error").at("code") == -32055);
    CHECK(r1->at("error").at("data").at("reason") == "deadline_exceeded");
    CHECK(invoked.load() == 0);

    // 2. Client cancel beats deadline: cancelling a queued request removes it from
    // manual_executor::pending_ and suppresses any -32055 reply.
    offset_ms.store(3000, std::memory_order_release);
    transport.send_in(call_tool_msg(2, "queued_expire"));
    transport.send_in({{"jsonrpc", "2.0"},
                       {"method", "notifications/cancelled"},
                       {"params", {{"requestId", 2}}}});
    offset_ms.store(20'000, std::memory_order_release);
    wake_deadline(server);
    CHECK(exec->pending_count() == 0);
    CHECK_FALSE(exec->poll_one());
    CHECK_FALSE(transport.wait_reply(2, 20ms).has_value());
    CHECK(invoked.load() == 0);

    // 3. In-flight deadline wakes stop_token cooperatively without real deadline sleep.
    // Because deadline_exceeded() compares against wall steady_clock (ADR-008 §2.1),
    // fake-clock expiration trips stop_requested() while wall deadline_exceeded() stays false.
    offset_ms.store(0, std::memory_order_release);
    transport.send_in(call_tool_msg(3, "in_flight"));
    REQUIRE(exec->poll_one());
    CHECK(saw_stop.load());
    CHECK_FALSE(saw_deadline_exceeded.load());
    auto r3 = transport.wait_reply(3);
    REQUIRE(r3.has_value());
    CHECK(r3->at("error").at("code") == -32055);

    // Direct wall-clock check for request_context::deadline_exceeded().
    const synapse::request_context past_ctx{.id = std::int64_t{99}, .stop = {},
                                           .deadline = std::chrono::steady_clock::now() - 1ms};
    const synapse::request_context future_ctx{.id = std::int64_t{100}, .stop = {},
                                             .deadline = std::chrono::steady_clock::now() + 60s};
    CHECK(past_ctx.deadline_exceeded());
    CHECK_FALSE(future_ctx.deadline_exceeded());

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v070.policy.replace_shrink_concurrency_and_raii_unregister", "[v070][policy][raii]") {
    policy_transport transport;
    synapse::server_options opts;
    opts.executor = std::make_shared<synapse::thread_pool_executor>(4, 32);
    opts.tool_burst = 100;
    opts.tool_requests_per_second = 100.0;
    synapse::server server(transport, {.name = "raii-test", .version = "0.7.0"}, opts);

    std::mutex mu;
    std::condition_variable cv;
    int entered = 0;
    bool release = false;

    REQUIRE(server.register_tool(
        make_tool("flex"),
        [&](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            {
                std::unique_lock lock(mu);
                ++entered;
                cv.notify_all();
                cv.wait(lock, [&] { return release; });
            }
            return synapse::tool_result::from_text("ok");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent, .max_concurrency = 2}));
    REQUIRE(server.start());
    transport.initialize();

    // Put 2 calls in flight, then shrink max_concurrency to 1.
    transport.send_in(call_tool_msg(1, "flex"));
    transport.send_in(call_tool_msg(2, "flex"));
    {
        std::unique_lock lock(mu);
        REQUIRE(cv.wait_for(lock, 3000ms, [&] { return entered == 2; }));
    }
    REQUIRE(server.replace_tool(
        make_tool("flex"),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("shrunk");
        },
        synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent, .max_concurrency = 1}));

    // New call rejected with -32054 while 2 in-flight calls drain.
    transport.send_in(call_tool_msg(3, "flex"));
    auto r3 = transport.wait_reply(3);
    REQUIRE(r3.has_value());
    CHECK(r3->at("error").at("code") == -32054);

    // Unregister mid-flight: RAII slot guards must stay safe and not crash.
    REQUIRE(server.unregister_tool("flex"));
    {
        std::lock_guard lock(mu);
        release = true;
    }
    cv.notify_all();
    REQUIRE(transport.wait_reply(1)->contains("result"));
    REQUIRE(transport.wait_reply(2)->contains("result"));

    server.stop();
    REQUIRE(server.wait());
}

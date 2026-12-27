#include <synapse/server.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct wire_transport {
    std::function<void(const json&)> message;
    std::function<void(synapse::close_reason)> closed;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<json> all_frames;
    std::vector<json> responses;
    std::vector<json> notifications;
    std::atomic<bool> stopped{false};
    std::atomic<std::size_t> frame_capacity{1'048'576};
    std::atomic<bool> reject_notifications_backpressure{false};

    std::size_t max_encoded_frame_bytes() const noexcept {
        return frame_capacity.load();
    }

    std::expected<void, synapse::sdk_error> start(
        decltype(message) on_message,
        decltype(closed) on_closed = {}) {
        message = std::move(on_message);
        closed = std::move(on_closed);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        const bool is_notif = !wire.contains("id") && wire.contains("method");
        if (is_notif && reject_notifications_backpressure.load()) {
            return std::unexpected(synapse::sdk_error{
                synapse::sdk_errc::resource_exhausted, "simulated outbound queue full"});
        }
        std::lock_guard lock(mutex);
        all_frames.push_back(wire);
        if (is_notif) {
            notifications.push_back(wire);
        } else {
            responses.push_back(wire);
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

    json next_response() {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, 3s, [&] { return !responses.empty(); })) return nullptr;
        auto wire = std::move(responses.front());
        responses.erase(responses.begin());
        return wire;
    }

    json request(int id, std::string method, json params = json::object()) {
        message({{"jsonrpc", "2.0"}, {"id", id}, {"method", std::move(method)}, {"params", std::move(params)}});
        return next_response();
    }

    json initialize_session(bool send_initialized = true) {
        auto reply = request(0, "initialize", {
            {"protocolVersion", "2025-11-25"},
            {"capabilities", json::object()},
            {"clientInfo", {{"name", "notif-test"}, {"version", "1.0"}}}
        });
        REQUIRE(reply.is_object());
        REQUIRE(reply.contains("result"));
        if (send_initialized) {
            message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        }
        return reply;
    }

    std::vector<json> drain_notifications() {
        std::lock_guard lock(mutex);
        std::vector<json> out;
        out.swap(notifications);
        return out;
    }

    std::vector<json> drain_all_frames() {
        std::lock_guard lock(mutex);
        std::vector<json> out;
        out.swap(all_frames);
        return out;
    }
};

synapse::tool simple_tool(std::string name) {
    return synapse::tool{
        .name = std::move(name),
        .description = "test tool",
        .inputSchema = {{"type", "object"}}
    };
}

} // namespace

TEST_CASE("v060.notifications.progress_tokens_validation_filter_and_backpressure", "[v060][notifications][progress]") {
    wire_transport transport;
    std::atomic<bool> rpc_filter_saw_inactive_sinks{false};
    std::atomic<bool> reentrant_progress_blocked{false};
    std::atomic<bool> reentrant_log_blocked{false};

    synapse::server_options options;
    options.enable_logging = true;
    synapse::server* server_ptr = nullptr;
    options.filter_output = [&](std::string_view op, std::string_view text,
                                const synapse::request_context& ctx)
        -> std::expected<std::string, synapse::handler_error> {
        if (op == "tools/call") {
            rpc_filter_saw_inactive_sinks =
                !ctx.can_report_progress() && !ctx.can_log() &&
                !ctx.report_progress(99.0) && !ctx.log(synapse::log_level::error, "re", json{{"x", 1}});
            if (server_ptr) {
                reentrant_log_blocked =
                    !server_ptr->notify_log(synapse::log_level::error, "re", json{{"nested", true}});
            }
        }
        if (op == "notifications/progress") {
            reentrant_progress_blocked =
                !ctx.can_report_progress() && !ctx.report_progress(1.0, std::nullopt, "");
            if (text == "reject-me") {
                return std::unexpected(synapse::handler_error{"blocked"});
            }
            if (text == "secret-msg") {
                return std::string("[redacted-progress]");
            }
        }
        return std::string(text);
    };

    synapse::server server(transport, {}, options);
    server_ptr = &server;

    bool nan_ok = true;
    bool inf_ok = true;
    bool ctrl_ok = true;
    bool filtered_reject_ok = true;
    bool valid_omitted_ok = false;
    bool valid_redacted_ok = false;

    REQUIRE(server.register_tool(
        simple_tool("prog"),
        [&](const json& args, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const std::string mode = args.value("mode", "all");
            if (mode == "all") {
                nan_ok = ctx.report_progress(std::numeric_limits<double>::quiet_NaN(), 10.0, "bad");
                inf_ok = ctx.report_progress(1.0, std::numeric_limits<double>::infinity(), "bad");
                ctrl_ok = ctx.report_progress(1.0, 2.0, std::string("bad\x1bmsg"));
                filtered_reject_ok = ctx.report_progress(1.0, 2.0, "reject-me");
                valid_omitted_ok = ctx.report_progress(1.0);
                valid_redacted_ok = ctx.report_progress(2.0, 2.0, "secret-msg");
            } else if (mode == "big") {
                CHECK_FALSE(ctx.report_progress(1.0, 2.0, std::string(4096, 'x')));
            } else if (mode == "backpressure") {
                CHECK_FALSE(ctx.report_progress(1.0, 2.0, "dropped"));
            }
            return synapse::tool_result::from_text("done");
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();
    (void)transport.drain_all_frames();

    // 1. String, negative int64_t, and >INT64_MAX uint64_t tokens.
    const auto str_rep = transport.request(1, "tools/call", {
        {"name", "prog"}, {"arguments", {{"mode", "all"}}}, {"_meta", {{"progressToken", "tok-str"}}}
    });
    REQUIRE(str_rep.contains("result"));
    CHECK_FALSE(nan_ok);
    CHECK_FALSE(inf_ok);
    CHECK_FALSE(ctrl_ok);
    CHECK_FALSE(filtered_reject_ok);
    CHECK(valid_omitted_ok);
    CHECK(valid_redacted_ok);
    CHECK(rpc_filter_saw_inactive_sinks.load());
    CHECK(reentrant_progress_blocked.load());
    CHECK(reentrant_log_blocked.load());

    const auto frames = transport.drain_all_frames();
    // 2 progress frames strictly BEFORE the RPC response.
    REQUIRE(frames.size() == 3);
    CHECK(frames[0]["method"] == "notifications/progress");
    CHECK(frames[0]["params"] == json{{"progressToken", "tok-str"}, {"progress", 1.0}});
    CHECK_FALSE(frames[0]["params"].contains("total"));
    CHECK_FALSE(frames[0]["params"].contains("message"));
    CHECK(frames[1]["method"] == "notifications/progress");
    CHECK(frames[1]["params"] == json{
        {"progressToken", "tok-str"},
        {"progress", 2.0},
        {"total", 2.0},
        {"message", "[redacted-progress]"}
    });
    CHECK(frames[2]["id"] == 1);
    (void)transport.drain_notifications();

    // 2. Negative int64_t & >INT64_MAX uint64_t tokens preserve exact wire types.
    const std::int64_t neg_tok = -123456789012LL;
    const std::uint64_t big_tok =
        static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 99ULL;
    REQUIRE(transport.request(2, "tools/call", {
        {"name", "prog"}, {"arguments", {{"mode", "all"}}}, {"_meta", {{"progressToken", neg_tok}}}
    }).contains("result"));
    auto neg_notifs = transport.drain_notifications();
    REQUIRE(neg_notifs.size() == 2);
    CHECK(neg_notifs[0]["params"]["progressToken"].get<std::int64_t>() == neg_tok);

    REQUIRE(transport.request(3, "tools/call", {
        {"name", "prog"}, {"arguments", {{"mode", "all"}}}, {"_meta", {{"progressToken", big_tok}}}
    }).contains("result"));
    auto big_notifs = transport.drain_notifications();
    REQUIRE(big_notifs.size() == 2);
    CHECK(big_notifs[0]["params"]["progressToken"].get<std::uint64_t>() == big_tok);

    // 3. Frame overflow & transport backpressure drop notification without tearing down healthy session.
    transport.frame_capacity = 256;
    const auto big_rep = transport.request(4, "tools/call", {
        {"name", "prog"}, {"arguments", {{"mode", "big"}}}, {"_meta", {{"progressToken", "tok-big"}}}
    });
    REQUIRE(big_rep.contains("result"));
    CHECK_FALSE(transport.stopped.load());
    CHECK(transport.drain_notifications().empty());

    transport.frame_capacity = 1'048'576;
    transport.reject_notifications_backpressure = true;
    const auto bp_rep = transport.request(5, "tools/call", {
        {"name", "prog"}, {"arguments", {{"mode", "backpressure"}}}, {"_meta", {{"progressToken", "tok-bp"}}}
    });
    REQUIRE(bp_rep.contains("result"));
    CHECK_FALSE(transport.stopped.load());
    transport.reject_notifications_backpressure = false;

    // Session remains healthy after notification drops.
    CHECK(transport.request(6, "ping")["result"] == json::object());

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v060.notifications.progress_suppressed_on_cancel_but_log_allowed_during_cleanup", "[v060][notifications][progress][logging]") {
    wire_transport transport;
    synapse::server_options options;
    options.enable_logging = true;
    synapse::server server(transport, {}, options);

    std::promise<void> entered;
    std::atomic<bool> progress_after_cancel{true};
    std::atomic<bool> can_progress_after_cancel{true};
    std::atomic<bool> log_after_cancel{false};
    std::atomic<bool> can_log_after_cancel{false};

    REQUIRE(server.register_tool(
        simple_tool("cancellable"),
        [&](const json&, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            std::mutex m;
            std::condition_variable_any cv;
            std::unique_lock lock(m);
            entered.set_value();
            cv.wait(lock, ctx.stop, [] { return false; });
            can_progress_after_cancel = ctx.can_report_progress();
            progress_after_cancel = ctx.report_progress(1.0, 2.0, "late");
            can_log_after_cancel = ctx.can_log();
            log_after_cancel = ctx.log(synapse::log_level::warning, "cleanup", json{{"cleaned", true}});
            return synapse::tool_result::from_text("cancelled");
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    transport.message({
        {"jsonrpc", "2.0"},
        {"id", 1},
        {"method", "tools/call"},
        {"params", {{"name", "cancellable"}, {"_meta", {{"progressToken", "tok-cancel"}}}}}
    });
    REQUIRE(entered.get_future().wait_for(2s) == std::future_status::ready);
    transport.message({
        {"jsonrpc", "2.0"},
        {"method", "notifications/cancelled"},
        {"params", {{"requestId", 1}}}
    });

    // Wait for worker to finish cleanup by syncing with a subsequent RPC on the worker.
    REQUIRE(transport.request(2, "tools/list").contains("result"));

    CHECK_FALSE(can_progress_after_cancel.load());
    CHECK_FALSE(progress_after_cancel.load());
    CHECK(can_log_after_cancel.load());
    CHECK(log_after_cancel.load());

    const auto notifs = transport.drain_notifications();
    REQUIRE(notifs.size() == 1);
    CHECK(notifs[0]["method"] == "notifications/message");
    CHECK(notifs[0]["params"]["level"] == "warning");
    CHECK(notifs[0]["params"]["logger"] == "cleanup");
    CHECK(notifs[0]["params"]["data"] == json{{"cleaned", true}});

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v060.notifications.logging_rfc5424_policy_antibypass_and_callback_scope", "[v060][notifications][logging]") {
    // 1. Disabled by default: logging/setLevel -> -32601, notify_log -> false.
    {
        wire_transport transport;
        synapse::server server(transport);
        REQUIRE(server.start());
        const auto init = transport.initialize_session();
        CHECK_FALSE(init["result"]["capabilities"].contains("logging"));
        const auto res = transport.request(1, "logging/setLevel", {{"level", "debug"}});
        REQUIRE(res.contains("error"));
        CHECK(res["error"]["code"] == -32601);
        CHECK_FALSE(server.notify_log(synapse::log_level::emergency, "sys", json{{"k", 1}}));
        CHECK(transport.drain_notifications().empty());
        server.stop();
        REQUIRE(server.wait());
    }

    // 2. Enabled: pre-ready rejection, strict validation, all 8 RFC 5424 thresholds,
    //    anti-bypass filter_output (string, structured, deep/corrupt re-parse), and callback_scope wait guard.
    {
        wire_transport transport;
        synapse::server_options options;
        options.enable_logging = true;
        options.default_log_level = synapse::log_level::warning;

        synapse::server* server_ptr = nullptr;
        std::atomic<int> filter_mode{0};
        std::atomic<bool> wait_rejected_from_filter{false};
        std::atomic<bool> wait_for_rejected_from_filter{false};

        options.filter_output = [&](std::string_view op, std::string_view text,
                                    const synapse::request_context& ctx)
            -> std::expected<std::string, synapse::handler_error> {
            CHECK(op == "notifications/message");
            CHECK_FALSE(ctx.can_log());
            CHECK_FALSE(ctx.can_report_progress());
            const int mode = filter_mode.load();
            if (mode == 1 && server_ptr) {
                wait_rejected_from_filter = !server_ptr->wait().has_value();
                wait_for_rejected_from_filter = !server_ptr->wait_for(0ms).has_value();
            } else if (mode == 2) {
                return std::string("{corrupt-json");
            } else if (mode == 3) {
                return std::string(70, '[') + "0" + std::string(70, ']');
            } else if (mode == 4 && text.find("SECRET") != std::string_view::npos) {
                std::string s(text);
                auto pos = s.find("SECRET");
                s.replace(pos, 6, "REDACTED");
                return s;
            } else if (mode == 5) {
                return std::string{};
            }
            return std::string(text);
        };

        synapse::server server(transport, {}, options);
        server_ptr = &server;
        REQUIRE(server.start());

        // Pre-ready: logging/setLevel -> -32600, notify_log -> false.
        CHECK(transport.request(100, "logging/setLevel", {{"level", "debug"}})["error"]["code"] == -32600);
        CHECK_FALSE(server.notify_log(synapse::log_level::emergency, "boot", json{{"ok", true}}));

        const auto init = transport.initialize_session();
        CHECK(init["result"]["capabilities"]["logging"] == json::object());

        // Invalid params & _meta -> -32602; unknown extra params keys ignored.
        int id = 1;
        for (const json& bad : {
                 json::object(),
                 json::array({"info"}),
                 json{{"level", "INFO"}},
                 json{{"level", "trace"}},
                 json{{"level", 3}},
                 json{{"level", "info"}, {"_meta", "not-object"}},
                 json{{"level", "info"}, {"_meta", {{"progressToken", true}}}},
             }) {
            const auto rep = transport.request(id++, "logging/setLevel", bad);
            REQUIRE(rep.contains("error"));
            CHECK(rep["error"]["code"] == -32602);
        }

        // Extra unknown top-level key allowed; returns strict {}.
        const auto ok_extra = transport.request(id++, "logging/setLevel", {
            {"level", "warning"}, {"unknownFutureKey", 42}
        });
        REQUIRE(ok_extra.contains("result"));
        CHECK(ok_extra["result"] == json::object());

        // All 8 RFC 5424 levels threshold check.
        constexpr std::array<std::pair<synapse::log_level, const char*>, 8> k_levels{{
            {synapse::log_level::debug, "debug"},
            {synapse::log_level::info, "info"},
            {synapse::log_level::notice, "notice"},
            {synapse::log_level::warning, "warning"},
            {synapse::log_level::error, "error"},
            {synapse::log_level::critical, "critical"},
            {synapse::log_level::alert, "alert"},
            {synapse::log_level::emergency, "emergency"},
        }};

        for (std::size_t thresh = 0; thresh < k_levels.size(); ++thresh) {
            const auto set_rep = transport.request(id++, "logging/setLevel", {
                {"level", k_levels[thresh].second}
            });
            REQUIRE(set_rep["result"] == json::object());
            for (std::size_t msg = 0; msg < k_levels.size(); ++msg) {
                const bool sent = server.notify_log(k_levels[msg].first, json{{"idx", msg}});
                CHECK(sent == (msg >= thresh));
            }
            const auto emitted = transport.drain_notifications();
            REQUIRE(emitted.size() == k_levels.size() - thresh);
            for (std::size_t k = 0; k < emitted.size(); ++k) {
                CHECK(emitted[k]["method"] == "notifications/message");
                CHECK(emitted[k]["params"]["level"] == k_levels[thresh + k].second);
                CHECK_FALSE(emitted[k]["params"].contains("logger"));
                CHECK(emitted[k]["params"]["data"] == json{{"idx", thresh + k}});
            }
        }

        // Reset threshold to debug for data & policy tests.
        REQUIRE(transport.request(id++, "logging/setLevel", {{"level", "debug"}})["result"] == json::object());

        // Null data accepted & present on wire; out-of-range enum rejected.
        CHECK(server.notify_log(synapse::log_level::info, "", json(nullptr)));
        CHECK_FALSE(server.notify_log(static_cast<synapse::log_level>(99), "x", json(1)));
        auto null_notifs = transport.drain_notifications();
        REQUIRE(null_notifs.size() == 1);
        CHECK(null_notifs[0]["params"].contains("data"));
        CHECK(null_notifs[0]["params"]["data"].is_null());
        CHECK_FALSE(null_notifs[0]["params"].contains("logger"));

        // Control chars / depth > 64 / NaN in data rejected fail-closed.
        CHECK_FALSE(server.notify_log(synapse::log_level::info, "bad\x1blogger", json("ok")));
        CHECK_FALSE(server.notify_log(synapse::log_level::info, "ok", json{{"k", "val\x07"}}));
        CHECK_FALSE(server.notify_log(synapse::log_level::info, "ok", json(std::numeric_limits<double>::quiet_NaN())));
        json deep = 1;
        for (int i = 0; i < 66; ++i) deep = json::array({std::move(deep)});
        CHECK_FALSE(server.notify_log(synapse::log_level::info, "ok", deep));
        CHECK(transport.drain_notifications().empty());

        // External notify_log enters callback_scope(this): filter_output -> wait() returns invalid_state.
        filter_mode = 1;
        CHECK(server.notify_log(synapse::log_level::info, "scope", json("hi")));
        CHECK(wait_rejected_from_filter.load());
        CHECK(wait_for_rejected_from_filter.load());
        (void)transport.drain_notifications();

        // Corrupt JSON or depth > 64 returned by filter_output fails closed.
        filter_mode = 2;
        CHECK_FALSE(server.notify_log(synapse::log_level::info, "", json{{"a", 1}}));
        filter_mode = 3;
        CHECK_FALSE(server.notify_log(synapse::log_level::info, "", json{{"a", 1}}));
        CHECK(transport.drain_notifications().empty());

        // Redaction on string data & structured JSON data.
        filter_mode = 4;
        CHECK(server.notify_log(synapse::log_level::error, "sec", json("token=SECRET")));
        CHECK(server.notify_log(synapse::log_level::error, "sec", json{{"nested", {"SECRET"}}}));
        auto redacted = transport.drain_notifications();
        REQUIRE(redacted.size() == 2);
        CHECK(redacted[0]["params"]["data"] == "token=REDACTED");
        CHECK(redacted[1]["params"]["data"] == json{{"nested", {"REDACTED"}}});

        // Empty filtered logger omits "logger" key cleanly.
        filter_mode = 5;
        CHECK(server.notify_log(synapse::log_level::info, "drop-me", json("kept")));
        auto empty_logger = transport.drain_notifications();
        REQUIRE(empty_logger.size() == 1);
        CHECK_FALSE(empty_logger[0]["params"].contains("logger"));

        server.stop();
        REQUIRE(server.wait());
        CHECK_FALSE(server.notify_log(synapse::log_level::emergency, "after-stop", json(1)));
    }
}

TEST_CASE("v060.notifications.subscriptions_lifecycle_cap_pruning_and_ordering", "[v060][notifications][subscribe]") {
    // 1. Disabled by default: subscribe & unsubscribe return -32601, notify_resource_updated returns false.
    {
        wire_transport transport;
        synapse::server server(transport);
        REQUIRE(server.register_resource(
            {"app://s", "S", "desc", std::nullopt},
            [](const synapse::request_context&) -> std::expected<synapse::resource_result, synapse::handler_error> {
                return synapse::resource_result::from_text("ok");
            }));
        REQUIRE(server.start());
        const auto init = transport.initialize_session();
        CHECK(init["result"]["capabilities"]["resources"] == json::object());
        CHECK(transport.request(1, "resources/subscribe", {{"uri", "app://s"}})["error"]["code"] == -32601);
        CHECK(transport.request(2, "resources/unsubscribe", {{"uri", "app://s"}})["error"]["code"] == -32601);
        CHECK_FALSE(server.notify_resource_updated("app://s"));
        server.stop();
        REQUIRE(server.wait());
    }

    // 2. Enabled: static + template URIs, cap -32053, idempotency, auto-pruning, ordering, and cancel safety.
    {
        wire_transport transport;
        synapse::server_options options;
        options.enable_resource_subscriptions = true;
        options.max_resource_subscriptions = 2;
        synapse::server server(transport, {}, options);

        auto res_fn = [](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_text("ok");
        };
        auto tpl_fn = [](const std::string&, const std::map<std::string, std::string>&,
                         const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_text("tpl");
        };
        REQUIRE(server.register_resource({"app://r1", "R1", "", std::nullopt}, res_fn));
        REQUIRE(server.register_resource({"app://r2", "R2", "", std::nullopt}, res_fn));
        REQUIRE(server.register_resource_template({"app://items/{id}", "Items", "", std::nullopt}, tpl_fn));

        REQUIRE(server.start());
        const auto init = transport.initialize_session();
        CHECK(init["result"]["capabilities"]["resources"]["subscribe"] == true);
        CHECK_FALSE(init["result"]["capabilities"]["resources"].contains("listChanged"));

        // Invalid params & malformed URI -> -32602; unknown URI -> -32002.
        CHECK(transport.request(1, "resources/subscribe", json::object())["error"]["code"] == -32602);
        CHECK(transport.request(2, "resources/subscribe", {{"uri", "relative/bad"}})["error"]["code"] == -32602);
        CHECK(transport.request(3, "resources/subscribe", {{"uri", "app://r1"}, {"_meta", 123}})["error"]["code"] == -32602);
        CHECK(transport.request(4, "resources/subscribe", {{"uri", "app://missing"}})["error"]["code"] == -32002);
        CHECK(transport.request(5, "resources/unsubscribe", {{"uri", "relative/bad"}})["error"]["code"] == -32602);

        // Subscribe to static resource (extra unknown key ignored) + template-matched URI.
        CHECK(transport.request(6, "resources/subscribe", {{"uri", "app://r1"}, {"extra", true}})["result"] == json::object());
        CHECK(transport.request(7, "resources/subscribe", {{"uri", "app://items/42"}})["result"] == json::object());

        // Idempotent re-subscribe succeeds even at max_resource_subscriptions == 2.
        CHECK(transport.request(8, "resources/subscribe", {{"uri", "app://r1"}})["result"] == json::object());

        // 3rd distinct URI hits -32053 subscription_limit.
        const auto capped = transport.request(9, "resources/subscribe", {{"uri", "app://r2"}});
        REQUIRE(capped.contains("error"));
        CHECK(capped["error"]["code"] == -32053);
        CHECK(capped["error"]["data"]["reason"] == "subscription_limit");

        // Delivery only to subscribed URIs.
        CHECK(server.notify_resource_updated("app://r1"));
        CHECK(server.notify_resource_updated("app://items/42"));
        CHECK_FALSE(server.notify_resource_updated("app://r2"));
        CHECK_FALSE(server.notify_resource_updated("relative/bad"));
        auto updates = transport.drain_notifications();
        REQUIRE(updates.size() == 2);
        CHECK(updates[0]["method"] == "notifications/resources/updated");
        CHECK(updates[0]["params"] == json{{"uri", "app://r1"}});
        CHECK(updates[1]["params"] == json{{"uri", "app://items/42"}});

        // Auto-pruning when template is unregistered frees capacity without pruning still-matched URIs.
        REQUIRE(server.unregister_resource_template("app://items/{id}"));
        CHECK_FALSE(server.notify_resource_updated("app://items/42"));
        // Freed slot allows subscribing to app://r2 now.
        CHECK(transport.request(10, "resources/subscribe", {{"uri", "app://r2"}})["result"] == json::object());

        // Unsubscribe stops delivery and is idempotent on unsubscribed/unknown URIs.
        CHECK(transport.request(11, "resources/unsubscribe", {{"uri", "app://r1"}})["result"] == json::object());
        CHECK(transport.request(12, "resources/unsubscribe", {{"uri", "app://r1"}})["result"] == json::object());
        CHECK(transport.request(13, "resources/unsubscribe", {{"uri", "app://never-existed"}})["result"] == json::object());
        CHECK_FALSE(server.notify_resource_updated("app://r1"));
        CHECK(server.notify_resource_updated("app://r2"));
        CHECK(transport.drain_notifications().size() == 1);

        server.stop();
        REQUIRE(server.wait());
        CHECK_FALSE(server.notify_resource_updated("app://r2"));
    }
}

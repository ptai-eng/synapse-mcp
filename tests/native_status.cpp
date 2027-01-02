#include "../examples/native_status_state.hpp"
#include <catch2/catch_test_macros.hpp>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <vector>

namespace {
using json = nlohmann::json;
using namespace std::chrono_literals;
struct reference_transport {
    std::function<void(const json&)> message;
    std::function<void(synapse::close_reason)> closed;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<json> output;
    std::vector<json> notifications;
    std::atomic<bool> stopped{false};
    std::expected<void, synapse::sdk_error> start(decltype(message) callback, decltype(closed) close = {}) {
        message = std::move(callback); closed = std::move(close); return {};
    }
    std::expected<void, synapse::sdk_error> send(const json& wire) {
        std::lock_guard lock(mutex);
        if (!wire.contains("id") && wire.contains("method")) {
            notifications.push_back(wire);
        } else {
            output.push_back(wire);
        }
        changed.notify_all();
        return {};
    }
    void stop() noexcept { if (!stopped.exchange(true) && closed) closed(synapse::close_reason::requested_stop); }
    std::expected<void, synapse::sdk_error> wait() { return {}; }
    std::expected<bool, synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }
    json request(int id, std::string method, json params = json::object()) {
        message({{"jsonrpc", "2.0"}, {"id", id}, {"method", std::move(method)}, {"params", std::move(params)}});
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, 2s, [&] { return !output.empty(); })) return nullptr;
        auto value = output.front(); output.erase(output.begin()); return value;
    }
    std::vector<json> drain_notifications() {
        std::lock_guard lock(mutex);
        std::vector<json> drained;
        drained.swap(notifications);
        return drained;
    }
};
} // namespace

TEST_CASE("M1.reference.real_state", "[M1][reference]") {
    std::atomic<long long> clock_ms{0};
    native_status_state state([&] {
        return std::chrono::steady_clock::time_point{} + std::chrono::milliseconds(clock_ms.load());
    });
    reference_transport transport;
    CHECK(synapse::server::server_info{}.version == "0.7.0");
    synapse::server server(transport, native_status_server_info(), native_status_server_options());
    REQUIRE(register_native_status(server, state));
    REQUIRE(server.start());
    auto initialized = transport.request(0, "initialize", {{"protocolVersion", "2025-11-25"},
        {"capabilities", json::object()}, {"clientInfo", {{"name", "test"}, {"version", "1"}}}});
    const auto& init_result = initialized.at("result");
    REQUIRE(init_result.at("serverInfo").at("name") == "native-status");
    REQUIRE(init_result.at("serverInfo").at("version") == "0.7.0");
    CHECK(init_result.at("serverInfo").at("title") == "Synapse Native Status Server");
    CHECK(init_result.at("serverInfo").at("websiteUrl") == "https://github.com/ptai-eng/synapse-mcp");
    REQUIRE(init_result.at("serverInfo").at("icons").size() == 1);
    CHECK(init_result.at("instructions").is_string());
    const auto& caps = init_result.at("capabilities");
    CHECK(caps.at("tools").at("listChanged") == true);
    CHECK(caps.at("resources").at("listChanged") == true);
    CHECK(caps.at("resources").at("subscribe") == true);
    CHECK(caps.at("prompts").at("listChanged") == true);
    CHECK(caps.at("logging") == json::object());
    CHECK(caps.at("completions") == json::object());
    transport.message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

    // tools/list rich metadata (app.mutate_demo, app.progress_demo, app.status)
    auto tools = transport.request(10, "tools/list");
    REQUIRE(tools.at("result").at("tools").size() == 3);
    CHECK(tools.at("result").at("tools")[0].at("name") == "app.mutate_demo");
    CHECK(tools.at("result").at("tools")[1].at("name") == "app.progress_demo");
    const auto& status_tool = tools.at("result").at("tools")[2];
    CHECK(status_tool.at("name") == "app.status");
    CHECK(status_tool.at("title") == "Application Status");
    CHECK(status_tool.at("outputSchema").at("type") == "object");
    CHECK(status_tool.at("annotations").at("readOnlyHint") == true);
    CHECK(status_tool.at("icons").size() == 1);

    // Subscribe to app://status before invoking app.status so update notification arrives.
    auto sub = transport.request(101, "resources/subscribe", {{"uri", "app://status"}});
    CHECK(sub.at("result") == json::object());

    clock_ms = 1234;
    auto tool = transport.request(1, "tools/call", {{"name", "app.status"}, {"arguments", json::object()}});
    auto first = json::parse(tool.at("result").at("content")[0].at("text").get<std::string>());
    CHECK(first.at("uptime_ms") == 1234);
    CHECK(first.at("handled_operations") == 1);
    CHECK(first.at("counter_scope") == "app.status tool invocations");
    CHECK(tool.at("result").at("structuredContent") == first);
    {
        const auto notifs = transport.drain_notifications();
        REQUIRE(notifs.size() == 1);
        CHECK(notifs[0].at("method") == "notifications/resources/updated");
        CHECK(notifs[0].at("params").at("uri") == "app://status");
    }

    auto unsub = transport.request(102, "resources/unsubscribe", {{"uri", "app://status"}});
    CHECK(unsub.at("result") == json::object());

    // Progress + RFC 5424 logging threshold check via app.progress_demo
    auto set_lvl = transport.request(103, "logging/setLevel", {{"level", "warning"}});
    CHECK(set_lvl.at("result") == json::object());
    auto prog_reply = transport.request(104, "tools/call", {
        {"name", "app.progress_demo"},
        {"arguments", {{"steps", 2}, {"logger", "native-test"}}},
        {"_meta", {{"progressToken", "tok-native-1"}}}
    });
    REQUIRE(prog_reply.contains("result"));
    CHECK(prog_reply.at("result").at("structuredContent").at("progress_emitted") == 2);
    CHECK(prog_reply.at("result").at("structuredContent").at("logs_emitted") == 1);
    {
        const auto notifs = transport.drain_notifications();
        REQUIRE(notifs.size() == 3);
        CHECK(notifs[0].at("method") == "notifications/progress");
        CHECK(notifs[0].at("params").at("progressToken") == "tok-native-1");
        CHECK(notifs[0].at("params").at("progress") == 1.0);
        CHECK(notifs[1].at("method") == "notifications/progress");
        CHECK(notifs[1].at("params").at("progress") == 2.0);
        CHECK(notifs[2].at("method") == "notifications/message");
        CHECK(notifs[2].at("params").at("level") == "warning");
        CHECK(notifs[2].at("params").at("logger") == "native-test");
    }

    // Dynamic mutation via app.mutate_demo emits list_changed and exposes app.dynamic_ping
    auto add_dyn = transport.request(105, "tools/call", {
        {"name", "app.mutate_demo"},
        {"arguments", {{"action", "add_tool"}}}
    });
    CHECK(add_dyn.at("result").at("structuredContent").at("applied") == true);
    {
        const auto notifs = transport.drain_notifications();
        REQUIRE(notifs.size() == 1);
        CHECK(notifs[0].at("method") == "notifications/tools/list_changed");
    }
    auto dyn_call = transport.request(106, "tools/call", {
        {"name", "app.dynamic_ping"}, {"arguments", json::object()}
    });
    CHECK(dyn_call.at("result").at("structuredContent") == json{{"dynamic", true}, {"ok", true}});
    auto rem_dyn = transport.request(107, "tools/call", {
        {"name", "app.mutate_demo"},
        {"arguments", {{"action", "remove_tool"}}}
    });
    CHECK(rem_dyn.at("result").at("structuredContent").at("applied") == true);
    {
        const auto notifs = transport.drain_notifications();
        REQUIRE(notifs.size() == 1);
        CHECK(notifs[0].at("method") == "notifications/tools/list_changed");
    }

    auto resource = transport.request(2, "resources/read", {{"uri", "app://status"}});
    auto snapshot = json::parse(resource.at("result").at("contents")[0].at("text").get<std::string>());
    CHECK(snapshot == first);

    // Binary badge resource
    auto resources = transport.request(11, "resources/list");
    REQUIRE(resources.at("result").at("resources").size() == 2);
    CHECK(resources.at("result").at("resources")[0].at("uri") == "app://badge.png");
    CHECK(resources.at("result").at("resources")[0].at("size") == 68);
    CHECK(resources.at("result").at("resources")[1].at("uri") == "app://status");

    auto badge = transport.request(12, "resources/read", {{"uri", "app://badge.png"}});
    REQUIRE(badge.at("result").at("contents").size() == 1);
    CHECK(badge.at("result").at("contents")[0].at("mimeType") == "image/png");
    const auto decoded_badge = synapse::from_base64(
        badge.at("result").at("contents")[0].at("blob").get<std::string>());
    REQUIRE(decoded_badge.has_value());
    REQUIRE(decoded_badge->size() == 68);
    constexpr std::array<unsigned char, 8> png_magic = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    for (std::size_t i = 0; i < png_magic.size(); ++i) {
        CHECK(std::to_integer<unsigned char>((*decoded_badge)[i]) == png_magic[i]);
    }

    // Resource template: runtime, counters, unknown
    auto templates = transport.request(13, "resources/templates/list");
    REQUIRE(templates.at("result").at("resourceTemplates").size() == 1);
    CHECK(templates.at("result").at("resourceTemplates")[0].at("uriTemplate") == "app://metrics/{section}");

    auto runtime_metrics = transport.request(14, "resources/read", {{"uri", "app://metrics/runtime"}});
    auto runtime_json = json::parse(runtime_metrics.at("result").at("contents")[0].at("text").get<std::string>());
    CHECK(runtime_json == json{{"section", "runtime"}, {"uptime_ms", 1234}});

    auto counters_metrics = transport.request(15, "resources/read", {{"uri", "app://metrics/counters"}});
    auto counters_json = json::parse(counters_metrics.at("result").at("contents")[0].at("text").get<std::string>());
    CHECK(counters_json == json{{"section", "counters"},
                                {"handled_operations", 1},
                                {"counter_scope", "app.status tool invocations"}});

    auto unknown_metrics = transport.request(16, "resources/read", {{"uri", "app://metrics/unknown"}});
    CHECK(unknown_metrics.at("error").at("code") == -32603);

    // Prompts: default, detailed embedded resource, invalid style
    auto prompt = transport.request(3, "prompts/get", {{"name", "explain_status"}});
    const auto& message = prompt.at("result").at("messages")[0];
    CHECK(message.at("role") == "user");
    auto text = message.at("content").at("text").get<std::string>();
    const std::string prefix = "Explain this application status: ";
    REQUIRE(text.starts_with(prefix));
    CHECK(json::parse(text.substr(prefix.size())) == first);

    auto detailed = transport.request(17, "prompts/get", {
        {"name", "explain_status"}, {"arguments", {{"style", "detailed"}}}
    });
    REQUIRE(detailed.at("result").at("messages").size() == 2);
    CHECK(detailed.at("result").at("messages")[0].at("role") == "user");
    const auto& embedded_msg = detailed.at("result").at("messages")[1];
    CHECK(embedded_msg.at("role") == "assistant");
    CHECK(embedded_msg.at("content").at("type") == "resource");
    CHECK(embedded_msg.at("content").at("resource").at("uri") == "app://status");
    CHECK(embedded_msg.at("content").at("resource").at("mimeType") == "application/json");
    CHECK(json::parse(embedded_msg.at("content").at("resource").at("text").get<std::string>()) == first);

    auto bad_style = transport.request(18, "prompts/get", {
        {"name", "explain_status"}, {"arguments", {{"style", "verbose"}}}
    });
    CHECK(bad_style.at("error").at("code") == -32603);

    // Completions: resource template & prompt
    auto res_comp = transport.request(19, "completion/complete", {
        {"ref", {{"type", "ref/resource"}, {"uri", "app://metrics/{section}"}}},
        {"argument", {{"name", "section"}, {"value", "r"}}}
    });
    CHECK(res_comp.at("result").at("completion").at("values") == json::array({"runtime"}));
    CHECK(res_comp.at("result").at("completion").at("total") == 1);
    CHECK(res_comp.at("result").at("completion").at("hasMore") == false);

    auto prompt_comp = transport.request(20, "completion/complete", {
        {"ref", {{"type", "ref/prompt"}, {"name", "explain_status"}}},
        {"argument", {{"name", "style"}, {"value", ""}}}
    });
    CHECK(prompt_comp.at("result").at("completion").at("values") == json::array({"brief", "detailed"}));
    CHECK(prompt_comp.at("result").at("completion").at("total") == 2);
    CHECK(prompt_comp.at("result").at("completion").at("hasMore") == false);

    clock_ms = 2234;
    tool = transport.request(4, "tools/call", {{"name", "app.status"}, {"arguments", json::object()}});
    auto second = json::parse(tool.at("result").at("content")[0].at("text").get<std::string>());
    CHECK(second.at("uptime_ms") == 2234);
    CHECK(second.at("handled_operations") == 2);
    CHECK(tool.at("result").at("structuredContent") == second);
    // Unsubscribed above -> zero notifications emitted for second app.status call.
    CHECK(transport.drain_notifications().empty());
    resource = transport.request(5, "resources/read", {{"uri", "app://status"}});
    CHECK(json::parse(resource.at("result").at("contents")[0].at("text").get<std::string>()) == second);
    server.stop(); REQUIRE(server.wait());
}

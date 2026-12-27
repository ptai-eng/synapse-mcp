#include <atomic>
#include <chrono>
#include <condition_variable>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <jsoncons/json.hpp>
#include <synapse/detail/schema_validator.hpp>
#include <synapse/mcp.hpp>
#include <synapse/protocol.hpp>

static_assert(NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR == 11
              && NLOHMANN_JSON_VERSION_PATCH == 3);

namespace {

struct consumer_transport {
    std::function<void(const nlohmann::json&)> message;
    std::function<void(synapse::close_reason)> closed;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<nlohmann::json> output;
    std::vector<nlohmann::json> notifications;
    std::atomic<bool> stopped{false};

    std::expected<void, synapse::sdk_error> start(decltype(message) cb, decltype(closed) close = {}) {
        message = std::move(cb);
        closed = std::move(close);
        return {};
    }
    std::expected<void, synapse::sdk_error> send(const nlohmann::json& wire) {
        std::lock_guard lock(mutex);
        if (!wire.contains("id") && wire.contains("method")) {
            notifications.push_back(wire);
        } else {
            output.push_back(wire);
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

    nlohmann::json request(int id, std::string method, nlohmann::json params = nlohmann::json::object()) {
        message({{"jsonrpc", "2.0"}, {"id", id}, {"method", std::move(method)}, {"params", std::move(params)}});
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, std::chrono::seconds(3), [&] { return !output.empty(); })) {
            return nullptr;
        }
        auto reply = output.front();
        output.erase(output.begin());
        return reply;
    }
};

} // namespace

int main() {
    std::expected<synapse::request, std::string> request{synapse::request{}};
    request->id = std::string{"consumer"};
    request->method = "ping";
    const nlohmann::json message = *request;
    const jsoncons::json dependency = jsoncons::json::object();
    const auto compiled = synapse::detail::compile_schema(
        nlohmann::json{{"pattern", R"(^\p{Letter}+$)"}}, {});
    if (!compiled || !compiled->validate("\xcf\x80") || compiled->validate("42")) return 2;
    if (!dependency.is_object() || message.at("jsonrpc") != "2.0" || message.at("method") != "ping") {
        return 1;
    }

    // Live v0.6.0 surface checks: outputSchema, resource template, completions, active progress sink,
    // dynamic post-start registration, logging, and subscriptions.
    consumer_transport transport;
    synapse::server_options options;
    options.enable_tools_list_changed = true;
    options.enable_resource_subscriptions = true;
    synapse::server server(transport, {.name = "consumer-check", .version = "0.6.0"}, options);

    std::atomic<bool> saw_progress{false};
    std::atomic<bool> ctx_flags_ok{false};

    synapse::tool metric_tool{
        .name = "consumer.metrics",
        .description = "Return structured consumer metrics",
        .inputSchema = {{"type", "object"}, {"additionalProperties", false}},
        .outputSchema = nlohmann::json{
            {"type", "object"},
            {"properties", {{"count", {{"type", "integer"}, {"minimum", 0}}}}},
            {"required", {"count"}},
            {"additionalProperties", false}
        }
    };
    if (!server.register_tool(std::move(metric_tool),
            [&](const nlohmann::json&, const synapse::request_context& ctx)
                -> std::expected<synapse::tool_result, synapse::handler_error> {
                saw_progress = ctx.has_progress_token();
                ctx_flags_ok = ctx.can_report_progress() && !ctx.can_log() && !ctx.stop_requested() &&
                               ctx.report_progress(1.0, 1.0, "done") &&
                               !ctx.log(synapse::log_level::info, "consumer", nlohmann::json{{"ok", true}});
                return synapse::tool_result::from_structured(nlohmann::json{{"count", 7}});
            })) {
        return 3;
    }

    synapse::resource_template item_tpl{
        .uriTemplate = "app://items/{id}",
        .name = "Item",
        .description = "Item by id",
        .mimeType = std::string("application/json")
    };
    if (!server.register_resource_template(std::move(item_tpl),
            [](const std::string&, const std::map<std::string, std::string>& vars,
               const synapse::request_context&)
                -> std::expected<synapse::resource_result, synapse::handler_error> {
                return synapse::resource_result::from_text(
                    nlohmann::json{{"id", vars.at("id")}}.dump());
            })) {
        return 4;
    }

    synapse::prompt greet_prompt{
        .name = "greet",
        .description = "Greet by tone",
        .arguments = {{.name = "tone", .description = "Greeting tone", .required = false}}
    };
    if (!server.register_prompt(std::move(greet_prompt),
            [](const std::map<std::string, std::string>&, const synapse::request_context&)
                -> std::expected<synapse::prompt_result, synapse::handler_error> {
                return synapse::prompt_result{{synapse::prompt_message::user_text("hi")}, std::nullopt};
            })) {
        return 5;
    }

    if (!server.register_resource_template_completion("app://items/{id}",
            [](const synapse::completion_request& req, const synapse::request_context&)
                -> std::expected<synapse::completion_result, synapse::handler_error> {
                std::vector<std::string> vals;
                for (const std::string_view c : {"alpha", "beta"}) {
                    if (c.starts_with(req.argument_value)) vals.emplace_back(c);
                }
                const auto total = vals.size();
                return synapse::completion_result{.values = std::move(vals), .total = total, .has_more = false};
            })) {
        return 6;
    }

    if (!server.register_prompt_completion("greet",
            [](const synapse::completion_request& req, const synapse::request_context&)
                -> std::expected<synapse::completion_result, synapse::handler_error> {
                std::vector<std::string> vals;
                for (const std::string_view c : {"casual", "formal"}) {
                    if (c.starts_with(req.argument_value)) vals.emplace_back(c);
                }
                const auto total = vals.size();
                return synapse::completion_result{.values = std::move(vals), .total = total, .has_more = false};
            })) {
        return 7;
    }

    if (!server.start()) return 8;
    const auto init = transport.request(0, "initialize", {
        {"protocolVersion", "2025-11-25"},
        {"capabilities", nlohmann::json::object()},
        {"clientInfo", {{"name", "consumer"}, {"version", "1"}}}
    });
    if (!init.contains("result") || !init["result"]["capabilities"].contains("completions")) {
        server.stop();
        (void)server.wait();
        return 9;
    }
    transport.message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

    const auto tool_reply = transport.request(1, "tools/call", {
        {"name", "consumer.metrics"},
        {"arguments", nlohmann::json::object()},
        {"_meta", {{"progressToken", "tok-1"}}}
    });
    const auto tpl_read = transport.request(2, "resources/read", {{"uri", "app://items/alpha"}});
    const auto tpl_comp = transport.request(3, "completion/complete", {
        {"ref", {{"type", "ref/resource"}, {"uri", "app://items/{id}"}}},
        {"argument", {{"name", "id"}, {"value", "a"}}}
    });
    const auto prompt_comp = transport.request(4, "completion/complete", {
        {"ref", {{"type", "ref/prompt"}, {"name", "greet"}}},
        {"argument", {{"name", "tone"}, {"value", "f"}}}
    });
    const auto sub_reply = transport.request(5, "resources/subscribe", {{"uri", "app://items/alpha"}});
    const bool updated_ok = server.notify_resource_updated("app://items/alpha");
    const auto dyn_added = server.register_tool(
        {.name = "consumer.dynamic", .description = "Dynamic tool", .inputSchema = {{"type", "object"}}},
        [](const nlohmann::json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("dyn");
        });

    server.stop();
    if (!server.wait()) return 10;

    if (!saw_progress.load() || !ctx_flags_ok.load()) return 11;
    if (!sub_reply.contains("result") || sub_reply["result"] != nlohmann::json::object() ||
        !updated_ok || !dyn_added.has_value()) {
        return 16;
    }
    bool saw_progress_wire = false;
    bool saw_updated_wire = false;
    bool saw_list_changed_wire = false;
    for (const auto& notif : transport.notifications) {
        const auto m = notif.value("method", "");
        if (m == "notifications/progress" && notif["params"]["progressToken"] == "tok-1") {
            saw_progress_wire = true;
        } else if (m == "notifications/resources/updated" && notif["params"]["uri"] == "app://items/alpha") {
            saw_updated_wire = true;
        } else if (m == "notifications/tools/list_changed") {
            saw_list_changed_wire = true;
        }
    }
    if (!saw_progress_wire || !saw_updated_wire || !saw_list_changed_wire) return 17;
    if (!tool_reply.contains("result") ||
        tool_reply["result"]["structuredContent"]["count"] != 7 ||
        nlohmann::json::parse(tool_reply["result"]["content"][0]["text"].get<std::string>())["count"] != 7) {
        return 12;
    }
    if (!tpl_read.contains("result") ||
        nlohmann::json::parse(tpl_read["result"]["contents"][0]["text"].get<std::string>())["id"] != "alpha") {
        return 13;
    }
    if (!tpl_comp.contains("result") ||
        tpl_comp["result"]["completion"]["values"] != nlohmann::json::array({"alpha"})) {
        return 14;
    }
    if (!prompt_comp.contains("result") ||
        prompt_comp["result"]["completion"]["values"] != nlohmann::json::array({"formal"})) {
        return 15;
    }
    return 0;
}

#pragma once

#include <synapse/server.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

inline constexpr std::string_view native_status_badge_base64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=";

inline synapse::icon native_status_icon() {
    return synapse::icon{
        .src = std::string("data:image/png;base64,") + std::string(native_status_badge_base64),
        .mimeType = std::string("image/png"),
        .sizes = {"1x1"},
        .theme = synapse::icon_theme::light
    };
}

inline synapse::server_info native_status_server_info() {
    return synapse::server_info{
        .name = "native-status",
        .version = "0.6.0",
        .title = std::string("Synapse Native Status Server"),
        .description = std::string(
            "Reference native C++23 MCP server exposing live application status, "
            "metrics templates, binary badge, completions, progress, logging, "
            "resource subscriptions, and dynamic capability mutations"),
        .websiteUrl = std::string("https://github.com/ptai-eng/synapse-mcp"),
        .icons = {native_status_icon()}
    };
}

inline synapse::server_options native_status_server_options(
    std::optional<std::size_t> list_page_size = std::nullopt) {
    synapse::server_options options;
    options.instructions =
        "Use app.status to inspect counters, app://metrics/{section} for runtime slices, "
        "completion/complete for valid sections or styles, app.progress_demo for progress/logging, "
        "and app.mutate_demo for dynamic capability updates.";
    options.list_page_size = list_page_size;
    options.enable_tools_list_changed = true;
    options.enable_resources_list_changed = true;
    options.enable_prompts_list_changed = true;
    options.enable_resource_subscriptions = true;
    options.enable_logging = true;
    options.default_log_level = synapse::log_level::info;
    options.max_resource_subscriptions = 256;
    return options;
}

// The counter records status-tool invocations; resource and prompt
// reads observe the same application-owned state without changing it.
class native_status_state {
public:
    using clock = std::chrono::steady_clock;
    using now_function = std::function<clock::time_point()>;

    explicit native_status_state(now_function now = [] { return clock::now(); })
        : now_(std::move(now)), started_(now_()) {}

    void record_operation() noexcept { operations_.fetch_add(1, std::memory_order_relaxed); }

    nlohmann::json snapshot() const {
        const auto current = now_();
        const auto elapsed = current > started_ ? current - started_ : clock::duration::zero();
        return {{"uptime_ms", std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()},
                {"handled_operations", operations_.load(std::memory_order_relaxed)},
                {"counter_scope", "app.status tool invocations"}};
    }

private:
    now_function now_;
    clock::time_point started_;
    std::atomic<std::uint64_t> operations_{0};
};

inline std::expected<void, synapse::sdk_error>
register_native_status(synapse::server& server, native_status_state& state) {
    auto badge = synapse::from_base64(native_status_badge_base64);
    if (!badge || badge->size() != 68) {
        return std::unexpected(synapse::sdk_error{
            synapse::sdk_errc::invalid_state, "Failed to decode embedded status badge PNG"});
    }
    auto badge_bytes = std::move(*badge);

    synapse::tool status_tool{
        .name = "app.status",
        .description = "Read the current application status",
        .inputSchema = {
            {"type", "object"},
            {"properties", nlohmann::json::object()},
            {"additionalProperties", false}
        },
        .title = std::string("Application Status"),
        .outputSchema = nlohmann::json{
            {"type", "object"},
            {"properties", {
                {"uptime_ms", {{"type", "integer"}, {"minimum", 0}}},
                {"handled_operations", {{"type", "integer"}, {"minimum", 0}}},
                {"counter_scope", {{"type", "string"}}}
            }},
            {"required", {"uptime_ms", "handled_operations", "counter_scope"}},
            {"additionalProperties", false}
        },
        .annotations = synapse::tool_annotations{
            .title = std::string("Read Status"),
            .readOnlyHint = true,
            .destructiveHint = false,
            .idempotentHint = false,
            .openWorldHint = false
        },
        .icons = {native_status_icon()}
    };
    auto tool = server.register_tool(
        std::move(status_tool),
        [&server, &state](const nlohmann::json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            state.record_operation();
            (void)server.notify_resource_updated("app://status");
            return synapse::tool_result::from_structured(state.snapshot());
        });
    if (!tool) return std::unexpected(tool.error());

    synapse::tool progress_tool{
        .name = "app.progress_demo",
        .description = "Emit deterministic progress notifications and RFC 5424 diagnostic logs",
        .inputSchema = {
            {"type", "object"},
            {"properties", {
                {"steps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}}},
                {"logger", {{"type", "string"}, {"minLength", 1}}}
            }},
            {"additionalProperties", false}
        },
        .title = std::string("Progress and Log Demo"),
        .outputSchema = nlohmann::json{
            {"type", "object"},
            {"properties", {
                {"steps", {{"type", "integer"}, {"minimum", 1}}},
                {"progress_emitted", {{"type", "integer"}, {"minimum", 0}}},
                {"logs_emitted", {{"type", "integer"}, {"minimum", 0}}}
            }},
            {"required", {"steps", "progress_emitted", "logs_emitted"}},
            {"additionalProperties", false}
        },
        .annotations = synapse::tool_annotations{
            .title = std::string("Emit Progress and Logs"),
            .readOnlyHint = true,
            .destructiveHint = false,
            .idempotentHint = true,
            .openWorldHint = false
        }
    };
    auto progress_reg = server.register_tool(
        std::move(progress_tool),
        [](const nlohmann::json& args, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const int steps = args.contains("steps") ? args.at("steps").get<int>() : 3;
            const std::string logger =
                args.contains("logger") ? args.at("logger").get<std::string>() : "native-status";
            int progress_emitted = 0;
            for (int i = 1; i <= steps; ++i) {
                if (ctx.report_progress(
                        static_cast<double>(i),
                        static_cast<double>(steps),
                        "step " + std::to_string(i) + "/" + std::to_string(steps))) {
                    ++progress_emitted;
                }
            }
            int logs_emitted = 0;
            if (ctx.log(synapse::log_level::debug, logger,
                        nlohmann::json{{"event", "progress_demo_debug"}, {"steps", steps}})) {
                ++logs_emitted;
            }
            if (ctx.log(synapse::log_level::warning, logger,
                        nlohmann::json{{"event", "progress_demo_warning"}, {"steps", steps}})) {
                ++logs_emitted;
            }
            return synapse::tool_result::from_structured(nlohmann::json{
                {"steps", steps},
                {"progress_emitted", progress_emitted},
                {"logs_emitted", logs_emitted}
            });
        });
    if (!progress_reg) return std::unexpected(progress_reg.error());

    synapse::tool mutate_tool{
        .name = "app.mutate_demo",
        .description = "Apply deterministic dynamic registry mutations or resource update notifications",
        .inputSchema = {
            {"type", "object"},
            {"properties", {
                {"action", {
                    {"type", "string"},
                    {"enum", {
                        "add_tool",
                        "remove_tool",
                        "add_resource",
                        "remove_resource",
                        "notify_status"
                    }}
                }}
            }},
            {"required", {"action"}},
            {"additionalProperties", false}
        },
        .title = std::string("Dynamic Capability Mutation Demo"),
        .outputSchema = nlohmann::json{
            {"type", "object"},
            {"properties", {
                {"action", {{"type", "string"}}},
                {"applied", {{"type", "boolean"}}}
            }},
            {"required", {"action", "applied"}},
            {"additionalProperties", false}
        },
        .annotations = synapse::tool_annotations{
            .title = std::string("Mutate Dynamic Surface"),
            .readOnlyHint = false,
            .destructiveHint = false,
            .idempotentHint = false,
            .openWorldHint = false
        }
    };
    auto mutate_reg = server.register_tool(
        std::move(mutate_tool),
        [&server](const nlohmann::json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const auto& action = args.at("action").get_ref<const std::string&>();
            bool applied = false;
            if (action == "add_tool") {
                synapse::tool dyn{
                    .name = "app.dynamic_ping",
                    .description = "Dynamically registered ping tool",
                    .inputSchema = {{"type", "object"}, {"additionalProperties", false}},
                    .title = std::string("Dynamic Ping"),
                    .outputSchema = nlohmann::json{
                        {"type", "object"},
                        {"properties", {
                            {"dynamic", {{"type", "boolean"}}},
                            {"ok", {{"type", "boolean"}}}
                        }},
                        {"required", {"dynamic", "ok"}},
                        {"additionalProperties", false}
                    }
                };
                applied = server.register_tool(
                    std::move(dyn),
                    [](const nlohmann::json&, const synapse::request_context&)
                        -> std::expected<synapse::tool_result, synapse::handler_error> {
                        return synapse::tool_result::from_structured(
                            nlohmann::json{{"dynamic", true}, {"ok", true}});
                    }).has_value();
            } else if (action == "remove_tool") {
                applied = server.unregister_tool("app.dynamic_ping").has_value();
            } else if (action == "add_resource") {
                synapse::resource dyn_res{
                    .uri = "app://dynamic",
                    .name = "Dynamic resource",
                    .description = "Dynamically registered resource",
                    .mimeType = std::string("application/json"),
                    .title = std::string("Dynamic Resource")
                };
                applied = server.register_resource(
                    std::move(dyn_res),
                    [](const synapse::request_context&)
                        -> std::expected<synapse::resource_result, synapse::handler_error> {
                        return synapse::resource_result::from_text(
                            nlohmann::json{{"dynamic", true}}.dump());
                    }).has_value();
            } else if (action == "remove_resource") {
                applied = server.unregister_resource("app://dynamic").has_value();
            } else if (action == "notify_status") {
                applied = server.notify_resource_updated("app://status");
            }
            return synapse::tool_result::from_structured(nlohmann::json{
                {"action", action},
                {"applied", applied}
            });
        });
    if (!mutate_reg) return std::unexpected(mutate_reg.error());

    synapse::resource status_resource{
        .uri = "app://status",
        .name = "Application status",
        .description = "A snapshot of the application state",
        .mimeType = std::string("application/json"),
        .title = std::string("Status Snapshot")
    };
    auto resource = server.register_resource(
        std::move(status_resource),
        [&state](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_text(state.snapshot().dump());
        });
    if (!resource) return std::unexpected(resource.error());

    synapse::resource badge_resource{
        .uri = "app://badge.png",
        .name = "Status badge",
        .description = "Binary 1x1 PNG status badge",
        .mimeType = std::string("image/png"),
        .title = std::string("Status Badge PNG"),
        .size = std::uint64_t{68}
    };
    auto badge_reg = server.register_resource(
        std::move(badge_resource),
        [bytes = std::move(badge_bytes)](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_blob(bytes);
        });
    if (!badge_reg) return std::unexpected(badge_reg.error());

    synapse::resource_template metrics_template{
        .uriTemplate = "app://metrics/{section}",
        .name = "Application metrics section",
        .description = "Read a named metrics section (runtime or counters)",
        .mimeType = std::string("application/json"),
        .title = std::string("Runtime Metrics Section")
    };
    auto tpl_reg = server.register_resource_template(
        std::move(metrics_template),
        [&state](const std::string&, const std::map<std::string, std::string>& vars,
                 const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            const auto found = vars.find("section");
            if (found == vars.end()) {
                return std::unexpected(synapse::handler_error{"Unknown metrics section"});
            }
            const auto snap = state.snapshot();
            if (found->second == "runtime") {
                return synapse::resource_result::from_text(
                    nlohmann::json{{"section", "runtime"},
                                   {"uptime_ms", snap.at("uptime_ms")}}.dump());
            }
            if (found->second == "counters") {
                return synapse::resource_result::from_text(
                    nlohmann::json{{"section", "counters"},
                                   {"handled_operations", snap.at("handled_operations")},
                                   {"counter_scope", snap.at("counter_scope")}}.dump());
            }
            return std::unexpected(synapse::handler_error{"Unknown metrics section"});
        });
    if (!tpl_reg) return std::unexpected(tpl_reg.error());

    synapse::prompt explain_prompt{
        .name = "explain_status",
        .description = "Explain the current application status",
        .arguments = {
            synapse::prompt_argument{
                .name = "style",
                .description = "Explanation style (brief or detailed)",
                .required = false,
                .title = std::string("Output Style")
            }
        },
        .title = std::string("Explain Application Status")
    };
    auto prompt_reg = server.register_prompt(
        std::move(explain_prompt),
        [&state](const std::map<std::string, std::string>& arguments, const synapse::request_context&)
            -> std::expected<synapse::prompt_result, synapse::handler_error> {
            bool detailed = false;
            if (const auto it = arguments.find("style"); it != arguments.end()) {
                if (it->second == "detailed") {
                    detailed = true;
                } else if (it->second != "brief") {
                    return std::unexpected(synapse::handler_error{"Unknown style"});
                }
            }
            const auto dumped = state.snapshot().dump();
            std::vector<synapse::prompt_message> messages;
            messages.push_back(synapse::prompt_message::user_text(
                "Explain this application status: " + dumped));
            if (detailed) {
                messages.push_back(synapse::prompt_message{
                    .role = synapse::prompt_role::assistant,
                    .content = synapse::embedded_resource{
                        .resource = synapse::resource_contents::from_text(
                            "app://status", dumped, std::string("application/json"))
                    }
                });
            }
            return synapse::prompt_result{.messages = std::move(messages), .description = std::nullopt};
        });
    if (!prompt_reg) return std::unexpected(prompt_reg.error());

    auto tpl_comp = server.register_resource_template_completion(
        "app://metrics/{section}",
        [](const synapse::completion_request& req, const synapse::request_context&)
            -> std::expected<synapse::completion_result, synapse::handler_error> {
            std::vector<std::string> values;
            if (req.argument_name == "section") {
                for (const std::string_view candidate : {"runtime", "counters"}) {
                    if (candidate.starts_with(req.argument_value)) {
                        values.emplace_back(candidate);
                    }
                }
            }
            const auto count = values.size();
            return synapse::completion_result{
                .values = std::move(values),
                .total = count,
                .has_more = false
            };
        });
    if (!tpl_comp) return std::unexpected(tpl_comp.error());

    return server.register_prompt_completion(
        "explain_status",
        [](const synapse::completion_request& req, const synapse::request_context&)
            -> std::expected<synapse::completion_result, synapse::handler_error> {
            std::vector<std::string> values;
            if (req.argument_name == "style") {
                for (const std::string_view candidate : {"brief", "detailed"}) {
                    if (candidate.starts_with(req.argument_value)) {
                        values.emplace_back(candidate);
                    }
                }
            }
            const auto count = values.size();
            return synapse::completion_result{
                .values = std::move(values),
                .total = count,
                .has_more = false
            };
        });
}

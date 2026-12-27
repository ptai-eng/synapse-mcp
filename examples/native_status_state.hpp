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
        .version = "0.5.0",
        .title = std::string("Synapse Native Status Server"),
        .description = std::string(
            "Reference native C++23 MCP server exposing live application status, "
            "metrics templates, binary badge, and completions"),
        .websiteUrl = std::string("https://github.com/ptai-eng/synapse-mcp"),
        .icons = {native_status_icon()}
    };
}

inline synapse::server_options native_status_server_options(
    std::optional<std::size_t> list_page_size = std::nullopt) {
    synapse::server_options options;
    options.instructions =
        "Use app.status to inspect counters, app://metrics/{section} for runtime slices, "
        "and completion/complete for valid sections or styles.";
    options.list_page_size = list_page_size;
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
        [&state](const nlohmann::json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            state.record_operation();
            return synapse::tool_result::from_structured(state.snapshot());
        });
    if (!tool) return std::unexpected(tool.error());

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

#pragma once

#include <synapse/executor.hpp>
#include <synapse/handlers.hpp>
#include <synapse/observer.hpp>

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace synapse {

struct stdio_options {
    std::size_t max_frame_bytes = 1'048'576;
    std::size_t max_json_depth = 64;
    std::size_t max_outbound_bytes = 4'194'304;
    std::chrono::milliseconds flush_budget{250};
};

struct tool_rate_limit {
    std::size_t burst = 0;
    double requests_per_second = 0.0;
};

struct tool_policy {
    tool_concurrency concurrency = tool_concurrency::exclusive;
    std::optional<std::size_t> max_concurrency = std::nullopt;
    std::optional<tool_rate_limit> rate_limit = std::nullopt;
    std::optional<std::chrono::milliseconds> deadline = std::nullopt;
};

struct server_options {
    std::size_t max_pending_requests = 16;
    std::size_t tool_burst = 16;
    double tool_requests_per_second = 16.0;
    std::function<bool(std::string_view, const request_context&)> allow_tool = nullptr;
    std::function<std::expected<std::string, handler_error>(
        std::string_view, std::string_view, const request_context&)> filter_output = nullptr;
    std::function<std::chrono::steady_clock::time_point()> now = [] {
        return std::chrono::steady_clock::now();
    };
    std::optional<std::string> instructions = std::nullopt;
    std::optional<std::size_t> list_page_size = std::nullopt;
    std::size_t max_binary_content_bytes = 524'288;
    std::size_t max_icon_data_bytes = 65'536;
    bool enable_tools_list_changed = false;
    bool enable_resources_list_changed = false;
    bool enable_prompts_list_changed = false;
    bool enable_resource_subscriptions = false;
    bool enable_logging = false;
    log_level default_log_level = log_level::info;
    std::size_t max_resource_subscriptions = 256;
    // v0.7.0 (ADR-008): opt-in executor, observer, and default per-tool deadline.
    std::shared_ptr<synapse::executor> executor = nullptr;
    std::shared_ptr<synapse::server_observer> observer = nullptr;
    std::optional<std::chrono::milliseconds> default_tool_deadline = std::nullopt;
};

} // namespace synapse

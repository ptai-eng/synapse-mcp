#pragma once

#include <synapse/handlers.hpp>

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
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
};

} // namespace synapse

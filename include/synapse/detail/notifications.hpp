#pragma once

#include <synapse/detail/content_codec.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/stdio_framer.hpp>
#include <synapse/detail/uri.hpp>
#include <synapse/handlers.hpp>
#include <synapse/protocol.hpp>

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace synapse::detail {

enum class list_changed_category : std::uint8_t {
    tools,
    resources,
    prompts
};

[[nodiscard]] inline constexpr bool valid_log_level(log_level level) noexcept {
    const int value = static_cast<int>(level);
    return value >= static_cast<int>(log_level::debug) &&
           value <= static_cast<int>(log_level::emergency);
}

[[nodiscard]] inline constexpr std::optional<std::string_view>
log_level_name(log_level level) noexcept {
    switch (level) {
        case log_level::debug: return std::string_view{"debug"};
        case log_level::info: return std::string_view{"info"};
        case log_level::notice: return std::string_view{"notice"};
        case log_level::warning: return std::string_view{"warning"};
        case log_level::error: return std::string_view{"error"};
        case log_level::critical: return std::string_view{"critical"};
        case log_level::alert: return std::string_view{"alert"};
        case log_level::emergency: return std::string_view{"emergency"};
    }
    return std::nullopt;
}

[[nodiscard]] inline constexpr std::optional<log_level>
parse_log_level(std::string_view text) noexcept {
    if (text == "debug") return log_level::debug;
    if (text == "info") return log_level::info;
    if (text == "notice") return log_level::notice;
    if (text == "warning") return log_level::warning;
    if (text == "error") return log_level::error;
    if (text == "critical") return log_level::critical;
    if (text == "alert") return log_level::alert;
    if (text == "emergency") return log_level::emergency;
    return std::nullopt;
}

[[nodiscard]] inline constexpr bool log_level_enabled(
    log_level message_level, log_level threshold) noexcept {
    return valid_log_level(message_level) && valid_log_level(threshold) &&
           static_cast<int>(message_level) >= static_cast<int>(threshold);
}

[[nodiscard]] inline std::optional<log_level> parse_set_level_params(
    const std::optional<nlohmann::json>& params) {
    if (!params.has_value() || !params->is_object()) {
        return std::nullopt;
    }
    if (params->contains("_meta") && !params->at("_meta").is_object()) {
        return std::nullopt;
    }
    if (!params->contains("level") || !params->at("level").is_string()) {
        return std::nullopt;
    }
    return parse_log_level(params->at("level").get_ref<const std::string&>());
}

[[nodiscard]] inline std::optional<std::string> parse_resource_subscription_params(
    const std::optional<nlohmann::json>& params) {
    if (!params.has_value() || !params->is_object()) {
        return std::nullopt;
    }
    if (params->contains("_meta") && !params->at("_meta").is_object()) {
        return std::nullopt;
    }
    if (!params->contains("uri") || !params->at("uri").is_string()) {
        return std::nullopt;
    }
    const auto& uri = params->at("uri").get_ref<const std::string&>();
    if (!valid_resource_uri(uri)) {
        return std::nullopt;
    }
    return uri;
}

[[nodiscard]] inline std::optional<nlohmann::json> encode_progress_notification(
    const progress_token& token,
    double progress,
    std::optional<double> total,
    std::string_view message,
    const server_policy& policy,
    const request_context& context) {
    if (policy.in_filter_scope()) {
        return std::nullopt;
    }
    if (!std::isfinite(progress) || (total.has_value() && !std::isfinite(*total))) {
        return std::nullopt;
    }

    nlohmann::json wire_token;
    const bool token_valid = std::visit([&wire_token](const auto& value) -> bool {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string>) {
            if (!server_policy::valid_text(value)) {
                return false;
            }
            wire_token = value;
            return true;
        } else {
            wire_token = value;
            return true;
        }
    }, token);
    if (!token_valid) {
        return std::nullopt;
    }

    nlohmann::json params = {
        {"progressToken", std::move(wire_token)},
        {"progress", progress}
    };
    if (total.has_value()) {
        params["total"] = *total;
    }
    if (!message.empty()) {
        auto filtered = policy.filter("notifications/progress", message, context);
        if (!filtered.has_value()) {
            return std::nullopt;
        }
        if (!filtered->empty()) {
            params["message"] = std::move(*filtered);
        }
    }

    return nlohmann::json{
        {"jsonrpc", "2.0"},
        {"method", "notifications/progress"},
        {"params", std::move(params)}
    };
}

[[nodiscard]] inline std::optional<nlohmann::json> encode_log_notification(
    log_level level,
    std::string_view logger,
    const nlohmann::json& data,
    const server_policy& policy,
    const request_context& context) {
    if (policy.in_filter_scope()) {
        return std::nullopt;
    }
    const auto level_name = log_level_name(level);
    if (!level_name.has_value()) {
        return std::nullopt;
    }
    if (!valid_structured_json(data)) {
        return std::nullopt;
    }

    std::optional<std::string> final_logger;
    if (!logger.empty()) {
        auto filtered_logger = policy.filter("notifications/message", logger, context);
        if (!filtered_logger.has_value()) {
            return std::nullopt;
        }
        if (!filtered_logger->empty()) {
            final_logger = std::move(*filtered_logger);
        }
    }

    nlohmann::json final_data;
    if (data.is_string()) {
        auto filtered_text = policy.filter(
            "notifications/message", data.get_ref<const std::string&>(), context);
        if (!filtered_text.has_value()) {
            return std::nullopt;
        }
        final_data = std::move(*filtered_text);
    } else if (policy.has_output_filter()) {
        const std::string dumped = data.dump();
        auto filtered = policy.filter("notifications/message", dumped, context);
        if (!filtered.has_value()) {
            return std::nullopt;
        }
        if (*filtered == dumped) {
            final_data = data;
        } else {
            if (exceeds_json_depth(*filtered, max_structured_json_depth)) {
                return std::nullopt;
            }
            auto reparsed = nlohmann::json::parse(*filtered, nullptr, false);
            if (reparsed.is_discarded() || !valid_structured_json(reparsed)) {
                return std::nullopt;
            }
            final_data = std::move(reparsed);
        }
    } else {
        final_data = data;
    }

    nlohmann::json params = {
        {"level", std::string(*level_name)},
        {"data", std::move(final_data)}
    };
    if (final_logger.has_value()) {
        params["logger"] = std::move(*final_logger);
    }

    return nlohmann::json{
        {"jsonrpc", "2.0"},
        {"method", "notifications/message"},
        {"params", std::move(params)}
    };
}

[[nodiscard]] inline nlohmann::json encode_list_changed_notification(
    list_changed_category category) {
    std::string_view method = "notifications/tools/list_changed";
    switch (category) {
        case list_changed_category::tools:
            method = "notifications/tools/list_changed";
            break;
        case list_changed_category::resources:
            method = "notifications/resources/list_changed";
            break;
        case list_changed_category::prompts:
            method = "notifications/prompts/list_changed";
            break;
    }
    return nlohmann::json{
        {"jsonrpc", "2.0"},
        {"method", std::string(method)}
    };
}

[[nodiscard]] inline std::optional<nlohmann::json> encode_resource_updated_notification(
    std::string_view uri) {
    if (!valid_resource_uri(uri)) {
        return std::nullopt;
    }
    return nlohmann::json{
        {"jsonrpc", "2.0"},
        {"method", "notifications/resources/updated"},
        {"params", {{"uri", std::string(uri)}}}
    };
}

} // namespace synapse::detail

#pragma once

#include <synapse/detail/base64.hpp>
#include <synapse/detail/mime.hpp>
#include <synapse/detail/schema_validator.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/uri.hpp>
#include <synapse/handlers.hpp>
#include <synapse/protocol.hpp>
#include <synapse/server_options.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace synapse::detail {

inline constexpr std::size_t max_structured_json_depth = 64;

namespace content_codec_internal {

inline bool valid_structured_json_depth(const nlohmann::json& value, std::size_t depth) {
    if (depth > max_structured_json_depth) {
        return false;
    }
    if (value.is_binary() || value.is_discarded()) {
        return false;
    }
    if (value.is_number_float()) {
        return std::isfinite(value.get<double>());
    }
    if (value.is_string()) {
        return server_policy::valid_text(value.get_ref<const std::string&>());
    }
    if (value.is_array()) {
        for (const auto& element : value) {
            if (!valid_structured_json_depth(element, depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!server_policy::valid_text(it.key()) ||
                !valid_structured_json_depth(it.value(), depth + 1)) {
                return false;
            }
        }
        return true;
    }
    return true;
}

} // namespace content_codec_internal

inline bool valid_optional_text(const std::optional<std::string>& text) {
    return !text.has_value() || server_policy::valid_text(*text);
}

inline bool valid_icons(const std::vector<icon>& icons, std::size_t max_icon_data_bytes) noexcept {
    for (const auto& ic : icons) {
        if (!valid_icon(ic, max_icon_data_bytes)) {
            return false;
        }
    }
    return true;
}

inline bool valid_website_url(std::string_view url) noexcept {
    if (url.empty()) {
        return false;
    }
    for (const char ch : url) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20u || byte >= 0x7Fu) {
            return false;
        }
    }
    const auto colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return false;
    }
    const std::string_view scheme = url.substr(0, colon);
    const std::string_view rest = url.substr(colon + 1);
    if (!mime_internal::ascii_iequals(scheme, "https") &&
        !mime_internal::ascii_iequals(scheme, "http")) {
        return false;
    }
    if (!rest.starts_with("//") || !valid_resource_uri(url)) {
        return false;
    }
    const std::string_view after_slashes = rest.substr(2);
    const auto auth_end = after_slashes.find_first_of("/?#");
    std::string_view authority = after_slashes.substr(0, auth_end);
    if (const auto at = authority.find('@'); at != std::string_view::npos) {
        authority.remove_prefix(at + 1);
    }
    if (authority.empty()) {
        return false;
    }
    if (authority.starts_with('[')) {
        return true;
    }
    const auto port_colon = authority.find(':');
    return !authority.substr(0, port_colon).empty();
}

inline bool valid_tool_annotations(const std::optional<tool_annotations>& annotations) {
    return !annotations.has_value() || valid_optional_text(annotations->title);
}

inline bool valid_optional_content_annotations(
    const std::optional<content_annotations>& annotations) noexcept {
    return !annotations.has_value() || valid_content_annotations(*annotations);
}

inline bool valid_server_info(const server_info& info, std::size_t max_icon_data_bytes) {
    return !info.name.empty() && server_policy::valid_text(info.name) &&
           !info.version.empty() && server_policy::valid_text(info.version) &&
           valid_optional_text(info.title) &&
           valid_optional_text(info.description) &&
           (!info.websiteUrl.has_value() || valid_website_url(*info.websiteUrl)) &&
           valid_icons(info.icons, max_icon_data_bytes);
}

inline bool valid_schema_object_root(const schema& s) {
    return s.is_object() && s.contains("type") && s["type"] == "object" &&
           (!s.contains("properties") || s["properties"].is_object());
}

inline bool valid_structured_json(const nlohmann::json& value) {
    return content_codec_internal::valid_structured_json_depth(value, 0);
}

enum class progress_token_status {
    absent,
    present,
    invalid
};

struct parsed_progress_token {
    progress_token_status status = progress_token_status::absent;
    std::optional<progress_token> token = std::nullopt;
};

inline parsed_progress_token parse_progress_token(const std::optional<nlohmann::json>& params) {
    if (!params.has_value() || !params->is_object() || !params->contains("_meta")) {
        return {progress_token_status::absent, std::nullopt};
    }
    const auto& meta = params->at("_meta");
    if (!meta.is_object()) {
        return {progress_token_status::invalid, std::nullopt};
    }
    if (!meta.contains("progressToken")) {
        return {progress_token_status::absent, std::nullopt};
    }
    const auto& pt = meta.at("progressToken");
    if (pt.is_string()) {
        const auto& text = pt.get_ref<const std::string&>();
        if (!server_policy::valid_text(text)) {
            return {progress_token_status::invalid, std::nullopt};
        }
        return {progress_token_status::present, progress_token{text}};
    }
    if (pt.is_number_unsigned()) {
        return {progress_token_status::present, progress_token{pt.get<std::uint64_t>()}};
    }
    if (pt.is_number_integer()) {
        return {progress_token_status::present, progress_token{pt.get<std::int64_t>()}};
    }
    return {progress_token_status::invalid, std::nullopt};
}

inline std::expected<nlohmann::json, handler_error> encode_resource_contents(
    const resource_contents& rc,
    std::string_view fallback_uri,
    const std::optional<std::string>& fallback_mime,
    std::string_view method,
    const server_policy& policy,
    const server_options& options,
    const request_context& context) {
    std::string uri = rc.uri.empty() ? std::string(fallback_uri) : rc.uri;
    if (uri.empty() || !valid_resource_uri(uri)) {
        return std::unexpected(handler_error{"Invalid resource URI"});
    }
    const auto& mime = rc.mimeType.has_value() ? rc.mimeType : fallback_mime;
    if (mime.has_value() && !valid_mime_type(*mime)) {
        return std::unexpected(handler_error{"Invalid resource MIME type"});
    }

    if (std::holds_alternative<std::string>(rc.data)) {
        auto filtered = policy.filter(method, std::get<std::string>(rc.data), context);
        if (!filtered) {
            return std::unexpected(filtered.error());
        }
        nlohmann::json out = {{"uri", std::move(uri)}, {"text", std::move(*filtered)}};
        if (mime.has_value()) {
            out["mimeType"] = *mime;
        }
        return out;
    }

    const auto& blob = std::get<std::vector<std::byte>>(rc.data);
    if (blob.size() > options.max_binary_content_bytes) {
        return std::unexpected(handler_error{"Binary content exceeds size limit"});
    }
    nlohmann::json out = {{"uri", std::move(uri)}, {"blob", encode_base64(blob)}};
    if (mime.has_value()) {
        out["mimeType"] = *mime;
    }
    return out;
}

inline std::expected<nlohmann::json, handler_error> encode_content_block(
    const content_block& block,
    std::string_view method,
    const server_policy& policy,
    const server_options& options,
    const request_context& context) {
    return std::visit([&](const auto& item) -> std::expected<nlohmann::json, handler_error> {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, text_content>) {
            if (!valid_optional_content_annotations(item.annotations)) {
                return std::unexpected(handler_error{"Invalid content annotations"});
            }
            auto filtered = policy.filter(method, item.text, context);
            if (!filtered) {
                return std::unexpected(filtered.error());
            }
            nlohmann::json out = {{"type", "text"}, {"text", std::move(*filtered)}};
            if (item.annotations.has_value()) {
                out["annotations"] = *item.annotations;
            }
            return out;
        } else if constexpr (std::is_same_v<T, image_content>) {
            if (!mime_has_primary_type(item.mimeType, "image") ||
                item.data.size() > options.max_binary_content_bytes ||
                !valid_optional_content_annotations(item.annotations)) {
                return std::unexpected(handler_error{"Invalid image content"});
            }
            nlohmann::json out = {
                {"type", "image"},
                {"data", encode_base64(item.data)},
                {"mimeType", item.mimeType}
            };
            if (item.annotations.has_value()) {
                out["annotations"] = *item.annotations;
            }
            return out;
        } else if constexpr (std::is_same_v<T, audio_content>) {
            if (!mime_has_primary_type(item.mimeType, "audio") ||
                item.data.size() > options.max_binary_content_bytes ||
                !valid_optional_content_annotations(item.annotations)) {
                return std::unexpected(handler_error{"Invalid audio content"});
            }
            nlohmann::json out = {
                {"type", "audio"},
                {"data", encode_base64(item.data)},
                {"mimeType", item.mimeType}
            };
            if (item.annotations.has_value()) {
                out["annotations"] = *item.annotations;
            }
            return out;
        } else if constexpr (std::is_same_v<T, resource_link>) {
            if (!valid_resource_uri(item.uri) || item.name.empty() ||
                (item.mimeType.has_value() && !valid_mime_type(*item.mimeType)) ||
                !valid_optional_content_annotations(item.annotations) ||
                !valid_icons(item.icons, options.max_icon_data_bytes)) {
                return std::unexpected(handler_error{"Invalid resource link"});
            }
            auto filtered_name = policy.filter(method, item.name, context);
            if (!filtered_name) {
                return std::unexpected(filtered_name.error());
            }
            nlohmann::json out = {
                {"type", "resource_link"},
                {"uri", item.uri},
                {"name", std::move(*filtered_name)}
            };
            if (item.title.has_value()) {
                auto filtered_title = policy.filter(method, *item.title, context);
                if (!filtered_title) {
                    return std::unexpected(filtered_title.error());
                }
                out["title"] = std::move(*filtered_title);
            }
            if (item.description.has_value()) {
                auto filtered_desc = policy.filter(method, *item.description, context);
                if (!filtered_desc) {
                    return std::unexpected(filtered_desc.error());
                }
                out["description"] = std::move(*filtered_desc);
            }
            if (item.mimeType.has_value()) {
                out["mimeType"] = *item.mimeType;
            }
            if (item.size.has_value()) {
                out["size"] = *item.size;
            }
            if (item.annotations.has_value()) {
                out["annotations"] = *item.annotations;
            }
            if (!item.icons.empty()) {
                out["icons"] = item.icons;
            }
            return out;
        } else {
            static_assert(std::is_same_v<T, embedded_resource>);
            if (!valid_optional_content_annotations(item.annotations) ||
                item.resource.uri.empty() || !valid_resource_uri(item.resource.uri)) {
                return std::unexpected(handler_error{"Invalid embedded resource"});
            }
            auto encoded = encode_resource_contents(
                item.resource, "", std::nullopt, method, policy, options, context);
            if (!encoded) {
                return std::unexpected(encoded.error());
            }
            nlohmann::json out = {{"type", "resource"}, {"resource", std::move(*encoded)}};
            if (item.annotations.has_value()) {
                out["annotations"] = *item.annotations;
            }
            return out;
        }
    }, block);
}

inline std::expected<nlohmann::json, handler_error> encode_tool_success(
    const tool_result& result,
    const std::optional<compiled_schema>& output_validator,
    const server_policy& policy,
    const server_options& options,
    const request_context& context) {
    if (output_validator.has_value() &&
        (!result.structured_content.has_value() || !result.structured_content->is_object())) {
        return std::unexpected(handler_error{"Tool output rejected"});
    }

    std::optional<nlohmann::json> final_structured;
    std::string filtered_structured_text;
    if (result.structured_content.has_value()) {
        if (!result.structured_content->is_object() ||
            !valid_structured_json(*result.structured_content)) {
            return std::unexpected(handler_error{"Tool output rejected"});
        }
        if (output_validator.has_value() &&
            !output_validator->validate(*result.structured_content).has_value()) {
            return std::unexpected(handler_error{"Tool output rejected"});
        }
        const std::string dumped = result.structured_content->dump();
        auto filtered = policy.filter("tools/call", dumped, context);
        if (!filtered) {
            return std::unexpected(handler_error{"Tool output rejected"});
        }
        if (*filtered == dumped) {
            final_structured = *result.structured_content;
            if (result.content.empty()) {
                filtered_structured_text = std::move(*filtered);
            }
        } else {
            auto reparsed = nlohmann::json::parse(*filtered, nullptr, false);
            if (reparsed.is_discarded() || !reparsed.is_object() ||
                !valid_structured_json(reparsed)) {
                return std::unexpected(handler_error{"Tool output rejected"});
            }
            if (output_validator.has_value() &&
                !output_validator->validate(reparsed).has_value()) {
                return std::unexpected(handler_error{"Tool output rejected"});
            }
            if (result.content.empty()) {
                filtered_structured_text = reparsed.dump();
            }
            final_structured = std::move(reparsed);
        }
    }

    auto blocks = nlohmann::json::array();
    if (result.content.empty() && final_structured.has_value()) {
        blocks.push_back({{"type", "text"}, {"text", std::move(filtered_structured_text)}});
    } else {
        for (const auto& block : result.content) {
            auto encoded = encode_content_block(block, "tools/call", policy, options, context);
            if (!encoded) {
                return std::unexpected(handler_error{"Tool output rejected"});
            }
            blocks.push_back(std::move(*encoded));
        }
    }

    nlohmann::json out = {{"content", std::move(blocks)}};
    if (final_structured.has_value()) {
        out["structuredContent"] = std::move(*final_structured);
    }
    return out;
}

} // namespace synapse::detail

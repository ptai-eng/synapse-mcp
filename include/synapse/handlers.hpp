#pragma once

#include <synapse/detail/base64.hpp>
#include <synapse/errors.hpp>
#include <synapse/protocol.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace synapse {

class server;

using prompt_role = role;

using progress_token = std::variant<std::string, std::int64_t, std::uint64_t>;

enum class log_level {
    debug,
    info,
    notice,
    warning,
    error,
    critical,
    alert,
    emergency
};

namespace detail {

struct request_sinks {
    virtual ~request_sinks() = default;
    [[nodiscard]] virtual bool can_emit_progress() const noexcept { return false; }
    [[nodiscard]] virtual bool can_emit_log() const noexcept { return false; }
    virtual bool emit_progress(const progress_token&, double,
                               std::optional<double>, std::string_view) const noexcept {
        return false;
    }
    virtual bool emit_log(log_level, std::string_view,
                          const nlohmann::json&) const noexcept {
        return false;
    }
};

class request_sink_handle {
    const request_sinks* ptr_ = nullptr;
    friend class ::synapse::server;
    explicit constexpr request_sink_handle(const request_sinks* p) noexcept : ptr_(p) {}

public:
    constexpr request_sink_handle() noexcept = default;
    [[nodiscard]] static constexpr request_sink_handle inactive() noexcept {
        return request_sink_handle{};
    }
    [[nodiscard]] constexpr bool active() const noexcept { return ptr_ != nullptr; }
    [[nodiscard]] const request_sinks* get() const noexcept { return ptr_; }
};

} // namespace detail

struct request_context {
    json_rpc_id id;
    std::stop_token stop;
    std::optional<progress_token> progress = std::nullopt;
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt;
    detail::request_sink_handle sinks = detail::request_sink_handle::inactive();

    [[nodiscard]] bool stop_requested() const noexcept { return stop.stop_requested(); }
    [[nodiscard]] bool has_progress_token() const noexcept { return progress.has_value(); }
    // Uses wall steady_clock::now() because request_context stays a 5-member aggregate;
    // custom fake-clock callers should check stop_requested() or anchor near steady_clock.
    [[nodiscard]] bool deadline_exceeded() const noexcept {
        return deadline.has_value() && std::chrono::steady_clock::now() >= *deadline;
    }
    [[nodiscard]] bool can_report_progress() const noexcept {
        return progress.has_value() && sinks.active() && sinks.get()->can_emit_progress();
    }
    [[nodiscard]] bool can_log() const noexcept {
        return sinks.active() && sinks.get()->can_emit_log();
    }

    [[nodiscard]] bool report_progress(double value,
                                       std::optional<double> total = std::nullopt,
                                       std::string_view message = {}) const noexcept {
        if (!progress.has_value() || !sinks.active()) return false;
        return sinks.get()->emit_progress(*progress, value, total, message);
    }

    [[nodiscard]] bool log(log_level level, std::string_view logger,
                           const nlohmann::json& data) const noexcept {
        if (!sinks.active()) return false;
        return sinks.get()->emit_log(level, logger, data);
    }
};

struct text_content {
    std::string text;
    std::optional<content_annotations> annotations = std::nullopt;
};

struct image_content {
    std::vector<std::byte> data;
    std::string mimeType;
    std::optional<content_annotations> annotations = std::nullopt;
};

struct audio_content {
    std::vector<std::byte> data;
    std::string mimeType;
    std::optional<content_annotations> annotations = std::nullopt;
};

struct resource_link {
    std::string uri;
    std::string name;
    std::optional<std::string> title = std::nullopt;
    std::optional<std::string> description = std::nullopt;
    std::optional<std::string> mimeType = std::nullopt;
    std::optional<std::uint64_t> size = std::nullopt;
    std::optional<content_annotations> annotations = std::nullopt;
    std::vector<icon> icons = {}; // NOLINT(readability-redundant-member-init)
};

struct resource_contents {
    std::string uri;
    std::optional<std::string> mimeType = std::nullopt;
    std::variant<std::string, std::vector<std::byte>> data = std::string{};

    static resource_contents from_text(std::string uri, std::string text,
                                       std::optional<std::string> mime_type = std::nullopt) {
        return resource_contents{
            .uri = std::move(uri),
            .mimeType = std::move(mime_type),
            .data = std::move(text)
        };
    }

    static resource_contents from_blob(std::string uri, std::vector<std::byte> blob,
                                       std::optional<std::string> mime_type = std::nullopt) {
        return resource_contents{
            .uri = std::move(uri),
            .mimeType = std::move(mime_type),
            .data = std::move(blob)
        };
    }
};

struct embedded_resource {
    resource_contents resource;
    std::optional<content_annotations> annotations = std::nullopt;
};

using content_block = std::variant<
    text_content,
    image_content,
    audio_content,
    resource_link,
    embedded_resource>;

struct tool_result {
    std::vector<content_block> content = {}; // NOLINT(readability-redundant-member-init)
    std::optional<nlohmann::json> structured_content = std::nullopt;

    static tool_result from_text(std::string text) {
        return tool_result{.content = {text_content{.text = std::move(text)}}};
    }

    static tool_result from_structured(nlohmann::json data) {
        return tool_result{.structured_content = std::move(data)};
    }

    static tool_result from_structured(nlohmann::json data, std::vector<content_block> blocks) {
        return tool_result{
            .content = std::move(blocks),
            .structured_content = std::move(data)
        };
    }
};

struct resource_result {
    std::vector<resource_contents> contents = {}; // NOLINT(readability-redundant-member-init)

    static resource_result from_text(std::string text,
                                     std::optional<std::string> mime_type = std::nullopt,
                                     std::string uri = {}) {
        return resource_result{.contents = {resource_contents{
            .uri = std::move(uri),
            .mimeType = std::move(mime_type),
            .data = std::move(text)
        }}};
    }

    static resource_result from_blob(std::vector<std::byte> blob,
                                     std::optional<std::string> mime_type = std::nullopt,
                                     std::string uri = {}) {
        return resource_result{.contents = {resource_contents{
            .uri = std::move(uri),
            .mimeType = std::move(mime_type),
            .data = std::move(blob)
        }}};
    }
};

struct prompt_message {
    prompt_role role;
    content_block content;

    static prompt_message user_text(std::string text) {
        return prompt_message{
            .role = prompt_role::user,
            .content = text_content{.text = std::move(text)}
        };
    }

    static prompt_message assistant_text(std::string text) {
        return prompt_message{
            .role = prompt_role::assistant,
            .content = text_content{.text = std::move(text)}
        };
    }
};

struct prompt_result {
    std::vector<prompt_message> messages = {}; // NOLINT(readability-redundant-member-init)
    std::optional<std::string> description = std::nullopt;
};

enum class completion_ref_kind {
    prompt,
    resource_template
};

struct completion_request {
    completion_ref_kind kind;
    std::string target;
    std::string argument_name;
    std::string argument_value;
    std::map<std::string, std::string> context_arguments = {}; // NOLINT(readability-redundant-member-init)
};

struct completion_result {
    std::vector<std::string> values = {}; // NOLINT(readability-redundant-member-init)
    std::optional<std::size_t> total = std::nullopt;
    std::optional<bool> has_more = std::nullopt;
};

using tool_handler = std::function<std::expected<tool_result, handler_error>(
    const nlohmann::json&, const request_context&)>;
using resource_handler = std::function<std::expected<resource_result, handler_error>(
    const request_context&)>;
using resource_template_handler = std::function<std::expected<resource_result, handler_error>(
    const std::string&, const std::map<std::string, std::string>&, const request_context&)>;
using prompt_handler = std::function<std::expected<prompt_result, handler_error>(
    const std::map<std::string, std::string>&, const request_context&)>;
using completion_handler = std::function<std::expected<completion_result, handler_error>(
    const completion_request&, const request_context&)>;

} // namespace synapse

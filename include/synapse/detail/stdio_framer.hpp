#pragma once

#include <synapse/server_options.hpp>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace synapse::detail {

enum class frame_parse_status {
    empty,
    message,
    parse_error,
    depth_limit
};

struct parsed_frame {
    frame_parse_status status = frame_parse_status::empty;
    nlohmann::json value;
};

inline bool exceeds_json_depth(std::string_view line, std::size_t max_json_depth) noexcept {
    std::size_t depth = 0;
    bool quoted = false;
    bool escaped = false;
    for (const auto ch : line) {
        if (quoted) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') quoted = false;
        } else if (ch == '"') {
            quoted = true;
        } else if (ch == '{' || ch == '[') {
            if (depth == max_json_depth) return true;
            ++depth;
        } else if ((ch == '}' || ch == ']') && depth) {
            --depth;
        }
    }
    return false;
}

inline nlohmann::json parse_error_diagnostic() {
    return nlohmann::json{
        {"jsonrpc", "2.0"},
        {"id", nullptr},
        {"error", {{"code", -32700}, {"message", "Parse error"}}}
    };
}

inline parsed_frame parse_json_frame(std::string_view line, std::size_t max_json_depth) {
    if (line.empty()) return {frame_parse_status::empty, {}};
    if (exceeds_json_depth(line, max_json_depth)) return {frame_parse_status::depth_limit, {}};
    try {
        return {frame_parse_status::message, nlohmann::json::parse(line)};
    } catch (const nlohmann::json::parse_error&) {
        return {frame_parse_status::parse_error, {}};
    } catch (const nlohmann::json::out_of_range& error) {
        // Only the parser's unrepresentable-number rejection is malformed
        // input. Other range and allocation failures keep their own path.
        if (error.id != 406) throw;
        return {frame_parse_status::parse_error, {}};
    }
}

enum class framer_status {
    ok,
    protocol_limit,
    stopped
};

// Pure byte-stream framing and JSON depth-guard state machine shared by
// stdio_transport and fuzz/unit harnesses. Handles LF and CRLF normalization
// via pending_cr, enforces max_frame_bytes and max_json_depth before parse,
// and emits parsed JSON messages or JSON-RPC -32700 Parse error diagnostics.
class stdio_framer {
public:
    stdio_framer(std::size_t max_frame_bytes, std::size_t max_json_depth) noexcept
        : max_frame_bytes_(max_frame_bytes), max_json_depth_(max_json_depth) {}

    explicit stdio_framer(const stdio_options& options) noexcept
        : stdio_framer(options.max_frame_bytes, options.max_json_depth) {}

    std::size_t max_frame_bytes() const noexcept { return max_frame_bytes_; }
    std::size_t max_json_depth() const noexcept { return max_json_depth_; }
    std::size_t buffered_bytes() const noexcept { return line_.size(); }
    bool has_pending_cr() const noexcept { return pending_cr_; }
    bool limit_exceeded() const noexcept { return limit_exceeded_; }

    template<class OnMessage, class OnParseError, class StopRequested>
    framer_status feed(std::span<const char> bytes,
                       OnMessage&& on_message,
                       OnParseError&& on_parse_error,
                       StopRequested&& stop_requested) {
        if (limit_exceeded_) return framer_status::protocol_limit;
        for (const char ch : bytes) {
            if (stop_requested()) return framer_status::stopped;
            if (ch == '\n') {
                pending_cr_ = false;
                const auto status = emit_line(on_message, on_parse_error);
                if (status != framer_status::ok) return status;
            } else if (ch == '\r') {
                if (pending_cr_ && !append_byte('\r')) return framer_status::protocol_limit;
                pending_cr_ = true;
            } else {
                if (pending_cr_) {
                    if (!append_byte('\r')) return framer_status::protocol_limit;
                    pending_cr_ = false;
                }
                if (!append_byte(ch)) return framer_status::protocol_limit;
            }
        }
        return framer_status::ok;
    }

    template<class OnMessage, class OnParseError>
    framer_status feed(std::span<const char> bytes,
                       OnMessage&& on_message,
                       OnParseError&& on_parse_error) {
        return feed(bytes,
                    std::forward<OnMessage>(on_message),
                    std::forward<OnParseError>(on_parse_error),
                    []() noexcept { return false; });
    }

    template<class OnMessage, class OnParseError>
    framer_status finish(OnMessage&& on_message, OnParseError&& on_parse_error) {
        if (limit_exceeded_) return framer_status::protocol_limit;
        if (pending_cr_) {
            if (!append_byte('\r')) return framer_status::protocol_limit;
            pending_cr_ = false;
        }
        if (line_.empty()) return framer_status::ok;
        return emit_line(on_message, on_parse_error);
    }

private:
    bool append_byte(char byte) {
        if (line_.size() >= max_frame_bytes_) {
            limit_exceeded_ = true;
            return false;
        }
        line_.push_back(byte);
        return true;
    }

    template<class OnMessage, class OnParseError>
    framer_status emit_line(OnMessage&& on_message, OnParseError&& on_parse_error) {
        parsed_frame parsed;
        {
            struct line_reset {
                std::string& line;
                ~line_reset() noexcept { line.clear(); }
            } reset{line_};
            parsed = parse_json_frame(line_, max_json_depth_);
        }
        switch (parsed.status) {
            case frame_parse_status::empty:
                return framer_status::ok;
            case frame_parse_status::depth_limit:
                limit_exceeded_ = true;
                return framer_status::protocol_limit;
            case frame_parse_status::parse_error:
                return on_parse_error(parse_error_diagnostic())
                    ? framer_status::ok
                    : framer_status::stopped;
            case frame_parse_status::message:
                return on_message(parsed.value)
                    ? framer_status::ok
                    : framer_status::stopped;
        }
        return framer_status::ok;
    }

    std::size_t max_frame_bytes_;
    std::size_t max_json_depth_;
    std::string line_;
    bool pending_cr_ = false;
    bool limit_exceeded_ = false;
};

} // namespace synapse::detail

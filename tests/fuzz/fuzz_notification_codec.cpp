#include <synapse/detail/content_codec.hpp>
#include <synapse/detail/notifications.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/stdio_framer.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace {

inline void fuzz_check(bool condition) noexcept {
    if (!condition) {
        std::abort();
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    try {
        const std::string_view raw(reinterpret_cast<const char*>(data), size);

        // 1. Direct RFC 5424 log-level parser determinism & round-trip.
        const auto parsed_level = synapse::detail::parse_log_level(raw);
        fuzz_check(parsed_level == synapse::detail::parse_log_level(raw));
        if (parsed_level.has_value()) {
            fuzz_check(synapse::detail::valid_log_level(*parsed_level));
            const auto name = synapse::detail::log_level_name(*parsed_level);
            fuzz_check(name.has_value() && *name == raw);
            fuzz_check(synapse::detail::log_level_enabled(*parsed_level, *parsed_level));
            fuzz_check(synapse::detail::log_level_enabled(*parsed_level, synapse::log_level::debug));
        }

        // Exercise list_changed encoder across all categories.
        for (const auto cat : {
                 synapse::detail::list_changed_category::tools,
                 synapse::detail::list_changed_category::resources,
                 synapse::detail::list_changed_category::prompts,
             }) {
            const auto lc = synapse::detail::encode_list_changed_notification(cat);
            fuzz_check(lc.at("jsonrpc") == "2.0");
            fuzz_check(lc.at("method").is_string());
            fuzz_check(!lc.contains("params"));
        }

        // 2. Parse as bounded JSON frame and exercise all v0.6.0 untrusted param parsers.
        const auto frame = synapse::detail::parse_json_frame(raw, 64);
        if (frame.status != synapse::detail::frame_parse_status::message) {
            return 0;
        }
        const std::optional<nlohmann::json> maybe_params = frame.value;

        // 2a. logging/setLevel params parser.
        const auto set_level = synapse::detail::parse_set_level_params(maybe_params);
        if (set_level.has_value()) {
            fuzz_check(synapse::detail::valid_log_level(*set_level));
            fuzz_check(frame.value.is_object());
            fuzz_check(frame.value.contains("level") && frame.value.at("level").is_string());
            const auto name = synapse::detail::log_level_name(*set_level);
            fuzz_check(name.has_value() && *name == frame.value.at("level").get<std::string_view>());
        }

        // 2b. resources/subscribe and resources/unsubscribe params parser.
        const auto sub_uri = synapse::detail::parse_resource_subscription_params(maybe_params);
        if (sub_uri.has_value()) {
            fuzz_check(frame.value.is_object());
            fuzz_check(synapse::detail::valid_resource_uri(*sub_uri));
            const auto updated = synapse::detail::encode_resource_updated_notification(*sub_uri);
            fuzz_check(updated.has_value());
            fuzz_check(updated->at("jsonrpc") == "2.0");
            fuzz_check(updated->at("method") == "notifications/resources/updated");
            fuzz_check(updated->at("params").at("uri") == *sub_uri);
        }

        // 2c. _meta.progressToken parser & notifications/progress encoder.
        const auto parsed_tok = synapse::detail::parse_progress_token(maybe_params);
        synapse::server_options policy_opts;
        policy_opts.filter_output = [](std::string_view, std::string_view text,
                                       const synapse::request_context&)
            -> std::expected<std::string, synapse::handler_error> {
            return std::string(text);
        };
        synapse::detail::server_policy policy(policy_opts);
        const synapse::request_context ctx{.id = std::int64_t{1}, .stop = {}};

        if (parsed_tok.status == synapse::detail::progress_token_status::present &&
            parsed_tok.token.has_value()) {
            const auto ok_prog = synapse::detail::encode_progress_notification(
                *parsed_tok.token, 1.0, 2.0, raw.substr(0, size > 64 ? 64 : size), policy, ctx);
            if (ok_prog.has_value()) {
                fuzz_check(ok_prog->at("jsonrpc") == "2.0");
                fuzz_check(ok_prog->at("method") == "notifications/progress");
                fuzz_check(ok_prog->at("params").contains("progressToken"));
                fuzz_check(ok_prog->at("params").at("progress").is_number());
            }

            // Non-finite progress/total must always be rejected.
            fuzz_check(!synapse::detail::encode_progress_notification(
                *parsed_tok.token,
                std::numeric_limits<double>::quiet_NaN(),
                std::nullopt,
                "nan",
                policy,
                ctx).has_value());
            fuzz_check(!synapse::detail::encode_progress_notification(
                *parsed_tok.token,
                1.0,
                std::numeric_limits<double>::infinity(),
                "inf",
                policy,
                ctx).has_value());
        }

        // 2d. notifications/message encoder with recursive JSON validation & filter_output.
        const auto level = parsed_level.value_or(synapse::log_level::info);
        const std::string_view logger_slice = raw.substr(0, size > 32 ? 32 : size);
        const auto encoded_log = synapse::detail::encode_log_notification(
            level, logger_slice, frame.value, policy, ctx);
        if (encoded_log.has_value()) {
            const auto expected_name = synapse::detail::log_level_name(level);
            fuzz_check(expected_name.has_value());
            fuzz_check(encoded_log->at("jsonrpc") == "2.0");
            fuzz_check(encoded_log->at("method") == "notifications/message");
            fuzz_check(encoded_log->at("params").at("level").is_string() &&
                       encoded_log->at("params").at("level").get<std::string_view>() ==
                           *expected_name);
            fuzz_check(encoded_log->at("params").contains("data"));
            fuzz_check(synapse::detail::valid_structured_json(encoded_log->at("params").at("data")));
            if (encoded_log->at("params").contains("logger")) {
                const auto& l = encoded_log->at("params").at("logger").get_ref<const std::string&>();
                fuzz_check(!l.empty());
                fuzz_check(synapse::detail::server_policy::valid_text(l));
            }
        }
    } catch (...) {
        std::abort();
    }
    return 0;
}

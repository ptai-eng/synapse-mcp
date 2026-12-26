#include <synapse/detail/message_decoder.hpp>
#include <synapse/detail/owned_executor.hpp>
#include <synapse/detail/stdio_framer.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <variant>

namespace {

inline void fuzz_check(bool condition) noexcept {
    if (!condition) {
        std::abort();
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    try {
        const std::string_view input(reinterpret_cast<const char*>(data), size);
        const auto parsed = synapse::detail::parse_json_frame(input, 64);
        if (parsed.status != synapse::detail::frame_parse_status::message) {
            return 0;
        }

        const auto& wire = parsed.value;
        (void)synapse::detail::is_request_id(wire);
        (void)synapse::detail::is_wire_error(wire);
        (void)synapse::detail::read_json_rpc_id(wire);

        const auto decoded = synapse::detail::decode_message(wire);
        if (!decoded) {
            const auto& failure = decoded.error();
            fuzz_check(failure.jsonrpc == "2.0");
            fuzz_check(!failure.result.has_value());
            fuzz_check(failure.err.has_value());
            fuzz_check(failure.err->code == static_cast<int>(synapse::error_code::invalid_request));
            fuzz_check(failure.err->message == "Invalid Request");
            fuzz_check(!failure.err->data.has_value());

            if (wire.is_object() && wire.contains("id") &&
                synapse::detail::is_request_id(wire.at("id"))) {
                const auto expected_id = synapse::detail::read_json_rpc_id(wire.at("id"));
                fuzz_check(synapse::detail::same_request_id(failure.id, expected_id));
            } else {
                fuzz_check(std::holds_alternative<std::nullptr_t>(failure.id));
            }

            const nlohmann::json encoded_failure = failure;
            const auto roundtrip = synapse::detail::decode_message(encoded_failure);
            fuzz_check(roundtrip.has_value());
            fuzz_check(std::holds_alternative<synapse::response>(*roundtrip));
            return 0;
        }

        std::visit([](const auto& msg) {
            using T = std::decay_t<decltype(msg)>;
            fuzz_check(msg.jsonrpc == "2.0");
            const nlohmann::json encoded = msg;
            const auto roundtrip = synapse::detail::decode_message(encoded);
            fuzz_check(roundtrip.has_value());
            fuzz_check(std::holds_alternative<T>(*roundtrip));

            if constexpr (std::is_same_v<T, synapse::request>) {
                fuzz_check(!std::holds_alternative<std::nullptr_t>(msg.id));
                if (msg.params.has_value()) {
                    fuzz_check(msg.params->is_object() || msg.params->is_array());
                }
                const auto& again = std::get<synapse::request>(*roundtrip);
                fuzz_check(synapse::detail::same_request_id(msg.id, again.id));
                fuzz_check(msg.method == again.method);
            } else if constexpr (std::is_same_v<T, synapse::notification>) {
                if (msg.params.has_value()) {
                    fuzz_check(msg.params->is_object() || msg.params->is_array());
                }
                const auto& again = std::get<synapse::notification>(*roundtrip);
                fuzz_check(msg.method == again.method);
            } else if constexpr (std::is_same_v<T, synapse::response>) {
                fuzz_check(msg.result.has_value() != msg.err.has_value());
                if (msg.result.has_value()) {
                    fuzz_check(!std::holds_alternative<std::nullptr_t>(msg.id));
                }
                const auto& again = std::get<synapse::response>(*roundtrip);
                fuzz_check(again.result.has_value() == msg.result.has_value());
                fuzz_check(again.err.has_value() == msg.err.has_value());
                if (msg.err.has_value()) {
                    fuzz_check(again.err->code == msg.err->code);
                    fuzz_check(again.err->message == msg.err->message);
                }
            }
        }, *decoded);
    } catch (...) {
        std::abort();
    }
    return 0;
}

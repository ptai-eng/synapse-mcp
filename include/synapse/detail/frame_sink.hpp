#pragma once

#include <synapse/protocol.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace synapse::detail {

// Single-pass bounded JSON frame encoder built directly on vendored
// nlohmann/json 3.11.3 output_adapter_protocol<char> (no std::ostream,
// no copy of response::result, and never allocates past limit + 1 bytes).
// `limit` counts JSON bytes EXCLUDING the trailing '\n' delimiter; encoded
// frames always end with '\n' (at most limit + 1 bytes total).
class frame_sink {
    struct overflow_error {};

    class bounded_string_adapter final : public nlohmann::detail::output_adapter_protocol<char> {
        std::string buffer_;
        const std::size_t limit_;

        void ensure_room(std::size_t count) {
            if (count > limit_ - buffer_.size()) throw overflow_error{};
            const std::size_t needed = buffer_.size() + count;
            if (needed > buffer_.capacity()) {
                const std::size_t max_cap = limit_ + 1;
                const std::size_t grown = buffer_.capacity() > max_cap / 2
                    ? max_cap
                    : buffer_.capacity() * 2;
                buffer_.reserve((std::min)(max_cap, (std::max)(needed, grown)));
            }
        }

    public:
        explicit bounded_string_adapter(std::size_t limit) : limit_(limit) {}

        void write_character(char c) override {
            ensure_room(1);
            buffer_.push_back(c);
        }

        void write_characters(const char* s, std::size_t length) override {
            if (length == 0) return;
            ensure_room(length);
            buffer_.append(s, length);
        }

        [[nodiscard]] std::string finish() {
            if (buffer_.capacity() < buffer_.size() + 1) {
                buffer_.reserve(buffer_.size() + 1);
            }
            buffer_.push_back('\n');
            return std::move(buffer_);
        }
    };

    using adapter_ptr = nlohmann::detail::output_adapter_t<char>;

    static adapter_ptr make_non_owning(bounded_string_adapter& adapter) noexcept {
        return adapter_ptr(std::shared_ptr<void>{}, &adapter);
    }

    static void dump_id(nlohmann::detail::serializer<nlohmann::json>& ser, const json_rpc_id& id) {
        std::visit([&](const auto& arg) {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, std::nullptr_t>) {
                ser.dump(nlohmann::json(nullptr), false, false, 0);
            } else {
                ser.dump(nlohmann::json(arg), false, false, 0);
            }
        }, id);
    }

public:
    // Encodes an arbitrary JSON value + trailing '\n' within `limit` JSON bytes.
    [[nodiscard]] static std::optional<std::string> encode(
        const nlohmann::json& value, std::size_t limit) {
        try {
            bounded_string_adapter adapter(limit);
            nlohmann::detail::serializer<nlohmann::json> ser(make_non_owning(adapter), ' ');
            ser.dump(value, false, false, 0);
            return adapter.finish();
        } catch (const overflow_error&) {
            return std::nullopt;
        } catch (const nlohmann::json::exception&) {
            return std::nullopt;
        }
    }

    // Encodes a JSON-RPC response + trailing '\n' in one pass without copying reply.result.
    // Field order matches nlohmann::json(reply).dump() byte-for-byte (sorted keys).
    [[nodiscard]] static std::optional<std::string> encode(
        const response& reply, std::size_t limit) {
        try {
            bounded_string_adapter adapter(limit);
            nlohmann::detail::serializer<nlohmann::json> ser(make_non_owning(adapter), ' ');
            if (reply.err.has_value()) {
                adapter.write_characters(R"({"error":{"code":)", 17);
                ser.dump(nlohmann::json(reply.err->code), false, false, 0);
                if (reply.err->data.has_value()) {
                    adapter.write_characters(R"(,"data":)", 8);
                    ser.dump(*reply.err->data, false, false, 0);
                }
                adapter.write_characters(R"(,"message":)", 11);
                ser.dump(nlohmann::json(reply.err->message), false, false, 0);
                adapter.write_characters(R"(},"id":)", 7);
                dump_id(ser, reply.id);
                adapter.write_characters(R"(,"jsonrpc":)", 11);
                if (reply.jsonrpc == "2.0") adapter.write_characters(R"("2.0")", 5);
                else ser.dump(nlohmann::json(reply.jsonrpc), false, false, 0);
                adapter.write_character('}');
            } else {
                adapter.write_characters(R"({"id":)", 6);
                dump_id(ser, reply.id);
                adapter.write_characters(R"(,"jsonrpc":)", 11);
                if (reply.jsonrpc == "2.0") adapter.write_characters(R"("2.0")", 5);
                else ser.dump(nlohmann::json(reply.jsonrpc), false, false, 0);
                adapter.write_characters(R"(,"result":)", 10);
                if (reply.result.has_value()) {
                    ser.dump(*reply.result, false, false, 0);
                } else {
                    adapter.write_characters("null", 4);
                }
                adapter.write_character('}');
            }
            return adapter.finish();
        } catch (const overflow_error&) {
            return std::nullopt;
        } catch (const nlohmann::json::exception&) {
            return std::nullopt;
        }
    }
};

} // namespace synapse::detail

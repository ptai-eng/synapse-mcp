#include <synapse/detail/base64.hpp>
#include <synapse/detail/pagination.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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
    const std::string_view token(reinterpret_cast<const char*>(data), size);

    // Exercise strict standard Base64 decoder determinism and canonical round-trip.
    const auto b64_first = synapse::detail::decode_base64(token);
    const auto b64_second = synapse::detail::decode_base64(token);
    fuzz_check(b64_first.has_value() == b64_second.has_value());
    const auto b64_size_only = synapse::detail::base64_internal::standard_decoded_size_if_valid(token);
    fuzz_check(b64_size_only.has_value() == b64_first.has_value());
    if (b64_first.has_value()) {
        fuzz_check(*b64_first == *b64_second);
        fuzz_check(*b64_size_only == b64_first->size());
        fuzz_check(synapse::detail::encode_base64(*b64_first) == token);
    }

    // Exercise strict unpadded Base64URL decoder determinism and canonical round-trip.
    const auto b64u_first = synapse::detail::decode_base64url_nopad(token);
    const auto b64u_second = synapse::detail::decode_base64url_nopad(token);
    fuzz_check(b64u_first.has_value() == b64u_second.has_value());
    if (b64u_first.has_value()) {
        fuzz_check(*b64u_first == *b64u_second);
        fuzz_check(synapse::detail::encode_base64url_nopad(*b64u_first) == token);
    }

    // Exercise cursor codec across all 4 list methods and generations {0, 1}.
    constexpr std::array<synapse::detail::list_method, 4> methods{
        synapse::detail::list_method::tools,
        synapse::detail::list_method::resources,
        synapse::detail::list_method::resource_templates,
        synapse::detail::list_method::prompts,
    };
    constexpr std::array<std::uint64_t, 2> generations{0u, 1u};

    for (const auto method : methods) {
        for (const auto gen : generations) {
            const auto first = synapse::detail::decode_cursor(token, method, gen);
            const auto second = synapse::detail::decode_cursor(token, method, gen);
            fuzz_check(first.has_value() == second.has_value());

            if (!first.has_value()) {
                continue;
            }

            // Determinism & structural invariants.
            fuzz_check(token.size() == synapse::detail::cursor_encoded_chars);
            fuzz_check(first->method == method);
            fuzz_check(first->generation == gen);
            fuzz_check(first->offset != 0u);
            fuzz_check(second->method == first->method);
            fuzz_check(second->generation == first->generation);
            fuzz_check(second->offset == first->offset);

            // Canonical round-trip re-encode invariant.
            const auto reencoded = synapse::detail::encode_cursor(first->method, first->offset, first->generation);
            fuzz_check(reencoded.has_value());
            fuzz_check(*reencoded == token);

            // Isolation invariants: cross-method and wrong-generation must fail.
            for (const auto other : methods) {
                if (other != method) {
                    fuzz_check(!synapse::detail::decode_cursor(token, other, gen).has_value());
                }
            }
            fuzz_check(!synapse::detail::decode_cursor(token, method, gen ^ 1u).has_value());

            // Mutation invariant: flipping any raw payload bit must fail decode.
            fuzz_check(b64u_first.has_value() && b64u_first->size() == synapse::detail::cursor_raw_bytes);
            auto flipped = *b64u_first;
            flipped[0] ^= std::byte{0x01};
            fuzz_check(!synapse::detail::decode_cursor(
                synapse::detail::encode_base64url_nopad(flipped), method, gen).has_value());

            // Pagination bounds invariant.
            constexpr std::size_t total_items = 64;
            constexpr std::size_t page_size = 8;
            const auto slice = synapse::detail::paginate_static(
                total_items, page_size, std::optional<std::string_view>{token}, method, gen);
            if (first->offset < total_items) {
                fuzz_check(slice.has_value());
                fuzz_check(slice->begin == static_cast<std::size_t>(first->offset));
                fuzz_check(slice->end > slice->begin && slice->end <= total_items);
                fuzz_check(slice->next_cursor.has_value() == (slice->end < total_items));
            } else {
                fuzz_check(!slice.has_value());
            }
        }
    }

    return 0;
}

#pragma once

#include <synapse/errors.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace synapse::detail {

namespace base64_internal {

inline constexpr std::string_view standard_alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
inline constexpr std::string_view url_alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
inline constexpr std::uint8_t invalid_sextet = 0xFFu;

inline constexpr std::array<std::uint8_t, 256> make_decode_table(char char62, char char63) noexcept {
    std::array<std::uint8_t, 256> table{};
    for (auto& entry : table) {
        entry = invalid_sextet;
    }
    for (std::uint8_t i = 0; i < 26u; ++i) {
        table[static_cast<std::size_t>('A' + i)] = i;
        table[static_cast<std::size_t>('a' + i)] = static_cast<std::uint8_t>(26u + i);
    }
    for (std::uint8_t i = 0; i < 10u; ++i) {
        table[static_cast<std::size_t>('0' + i)] = static_cast<std::uint8_t>(52u + i);
    }
    table[static_cast<std::size_t>(static_cast<unsigned char>(char62))] = 62u;
    table[static_cast<std::size_t>(static_cast<unsigned char>(char63))] = 63u;
    return table;
}

inline constexpr auto standard_decode_table = make_decode_table('+', '/');
inline constexpr auto url_decode_table = make_decode_table('-', '_');

inline std::optional<std::size_t> standard_decoded_size_if_valid(std::string_view input) noexcept {
    if (input.empty()) {
        return std::size_t{0};
    }
    if (input.size() % 4 != 0) {
        return std::nullopt;
    }

    std::size_t padding = 0;
    if (input[input.size() - 1] == '=') {
        padding = 1;
        if (input[input.size() - 2] == '=') {
            padding = 2;
        }
    }

    const std::size_t full_limit = (padding == 0) ? input.size() : (input.size() - 4);
    for (std::size_t i = 0; i < full_limit; i += 4) {
        const auto v0 = standard_decode_table[static_cast<unsigned char>(input[i])];
        const auto v1 = standard_decode_table[static_cast<unsigned char>(input[i + 1])];
        const auto v2 = standard_decode_table[static_cast<unsigned char>(input[i + 2])];
        const auto v3 = standard_decode_table[static_cast<unsigned char>(input[i + 3])];
        if ((v0 | v1 | v2 | v3) > 63u) {
            return std::nullopt;
        }
    }

    if (padding == 2) {
        const auto v0 = standard_decode_table[static_cast<unsigned char>(input[full_limit])];
        const auto v1 = standard_decode_table[static_cast<unsigned char>(input[full_limit + 1])];
        if ((v0 | v1) > 63u || (v1 & 0x0Fu) != 0u) {
            return std::nullopt;
        }
    } else if (padding == 1) {
        const auto v0 = standard_decode_table[static_cast<unsigned char>(input[full_limit])];
        const auto v1 = standard_decode_table[static_cast<unsigned char>(input[full_limit + 1])];
        const auto v2 = standard_decode_table[static_cast<unsigned char>(input[full_limit + 2])];
        if ((v0 | v1 | v2) > 63u || (v2 & 0x03u) != 0u) {
            return std::nullopt;
        }
    }

    return (input.size() / 4) * 3 - padding;
}

} // namespace base64_internal

inline constexpr std::size_t base64_encoded_size(std::size_t raw_bytes) noexcept {
    if (raw_bytes == 0) {
        return 0;
    }
    const std::size_t groups = (raw_bytes - 1) / 3 + 1;
    constexpr std::size_t max_groups = (std::numeric_limits<std::size_t>::max)() / 4;
    if (groups > max_groups) {
        return (std::numeric_limits<std::size_t>::max)();
    }
    return groups * 4;
}

inline std::string encode_base64(std::span<const std::byte> input) {
    if (input.empty()) {
        return {};
    }

    std::string out;
    out.reserve(base64_encoded_size(input.size()));

    std::size_t i = 0;
    for (; i + 3 <= input.size(); i += 3) {
        const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i]));
        const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i + 1]));
        const auto b2 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i + 2]));
        const std::uint32_t triple = (b0 << 16u) | (b1 << 8u) | b2;
        out.push_back(base64_internal::standard_alphabet[(triple >> 18u) & 0x3Fu]);
        out.push_back(base64_internal::standard_alphabet[(triple >> 12u) & 0x3Fu]);
        out.push_back(base64_internal::standard_alphabet[(triple >> 6u) & 0x3Fu]);
        out.push_back(base64_internal::standard_alphabet[triple & 0x3Fu]);
    }

    const std::size_t rem = input.size() - i;
    if (rem == 1) {
        const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i]));
        out.push_back(base64_internal::standard_alphabet[(b0 >> 2u) & 0x3Fu]);
        out.push_back(base64_internal::standard_alphabet[(b0 << 4u) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i]));
        const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i + 1]));
        const std::uint32_t pair = (b0 << 8u) | b1;
        out.push_back(base64_internal::standard_alphabet[(pair >> 10u) & 0x3Fu]);
        out.push_back(base64_internal::standard_alphabet[(pair >> 4u) & 0x3Fu]);
        out.push_back(base64_internal::standard_alphabet[(pair << 2u) & 0x3Fu]);
        out.push_back('=');
    }

    return out;
}

inline std::expected<std::vector<std::byte>, sdk_error> decode_base64(std::string_view input) {
    if (input.empty()) {
        return std::vector<std::byte>{};
    }
    if (input.size() % 4 != 0) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64 length"});
    }

    std::size_t padding = 0;
    if (input[input.size() - 1] == '=') {
        padding = 1;
        if (input[input.size() - 2] == '=') {
            padding = 2;
        }
    }

    const std::size_t full_limit = (padding == 0) ? input.size() : (input.size() - 4);
    std::vector<std::byte> out;
    out.reserve((input.size() / 4) * 3 - padding);

    for (std::size_t i = 0; i < full_limit; i += 4) {
        const auto v0 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[i])];
        const auto v1 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[i + 1])];
        const auto v2 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[i + 2])];
        const auto v3 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[i + 3])];
        if ((v0 | v1 | v2 | v3) > 63u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64 character"});
        }
        const std::uint32_t triple = (static_cast<std::uint32_t>(v0) << 18u) |
                                     (static_cast<std::uint32_t>(v1) << 12u) |
                                     (static_cast<std::uint32_t>(v2) << 6u) |
                                     static_cast<std::uint32_t>(v3);
        out.push_back(static_cast<std::byte>((triple >> 16u) & 0xFFu));
        out.push_back(static_cast<std::byte>((triple >> 8u) & 0xFFu));
        out.push_back(static_cast<std::byte>(triple & 0xFFu));
    }

    if (padding == 2) {
        const auto v0 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[full_limit])];
        const auto v1 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[full_limit + 1])];
        if ((v0 | v1) > 63u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64 character"});
        }
        if ((v1 & 0x0Fu) != 0u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Non-canonical Base64 trailing bits"});
        }
        out.push_back(static_cast<std::byte>((v0 << 2u) | (v1 >> 4u)));
    } else if (padding == 1) {
        const auto v0 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[full_limit])];
        const auto v1 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[full_limit + 1])];
        const auto v2 = base64_internal::standard_decode_table[static_cast<unsigned char>(input[full_limit + 2])];
        if ((v0 | v1 | v2) > 63u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64 character"});
        }
        if ((v2 & 0x03u) != 0u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Non-canonical Base64 trailing bits"});
        }
        out.push_back(static_cast<std::byte>((v0 << 2u) | (v1 >> 4u)));
        out.push_back(static_cast<std::byte>(((v1 & 0x0Fu) << 4u) | (v2 >> 2u)));
    }

    return out;
}

inline std::string encode_base64url_nopad(std::span<const std::byte> input) {
    if (input.empty()) {
        return {};
    }

    const std::size_t full_groups = input.size() / 3;
    const std::size_t rem_bytes = input.size() % 3;
    std::string out;
    out.reserve(full_groups * 4 + (rem_bytes == 0 ? 0 : rem_bytes + 1));

    std::size_t i = 0;
    for (; i + 3 <= input.size(); i += 3) {
        const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i]));
        const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i + 1]));
        const auto b2 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i + 2]));
        const std::uint32_t triple = (b0 << 16u) | (b1 << 8u) | b2;
        out.push_back(base64_internal::url_alphabet[(triple >> 18u) & 0x3Fu]);
        out.push_back(base64_internal::url_alphabet[(triple >> 12u) & 0x3Fu]);
        out.push_back(base64_internal::url_alphabet[(triple >> 6u) & 0x3Fu]);
        out.push_back(base64_internal::url_alphabet[triple & 0x3Fu]);
    }

    const std::size_t rem = input.size() - i;
    if (rem == 1) {
        const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i]));
        out.push_back(base64_internal::url_alphabet[(b0 >> 2u) & 0x3Fu]);
        out.push_back(base64_internal::url_alphabet[(b0 << 4u) & 0x3Fu]);
    } else if (rem == 2) {
        const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i]));
        const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(input[i + 1]));
        const std::uint32_t pair = (b0 << 8u) | b1;
        out.push_back(base64_internal::url_alphabet[(pair >> 10u) & 0x3Fu]);
        out.push_back(base64_internal::url_alphabet[(pair >> 4u) & 0x3Fu]);
        out.push_back(base64_internal::url_alphabet[(pair << 2u) & 0x3Fu]);
    }

    return out;
}

inline std::expected<std::vector<std::byte>, sdk_error> decode_base64url_nopad(std::string_view input) {
    if (input.empty()) {
        return std::vector<std::byte>{};
    }

    const std::size_t rem = input.size() % 4;
    if (rem == 1) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64URL length"});
    }

    const std::size_t full_limit = input.size() - rem;
    std::vector<std::byte> out;
    out.reserve((full_limit / 4) * 3 + (rem == 0 ? 0 : rem - 1));

    for (std::size_t i = 0; i < full_limit; i += 4) {
        const auto v0 = base64_internal::url_decode_table[static_cast<unsigned char>(input[i])];
        const auto v1 = base64_internal::url_decode_table[static_cast<unsigned char>(input[i + 1])];
        const auto v2 = base64_internal::url_decode_table[static_cast<unsigned char>(input[i + 2])];
        const auto v3 = base64_internal::url_decode_table[static_cast<unsigned char>(input[i + 3])];
        if ((v0 | v1 | v2 | v3) > 63u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64URL character"});
        }
        const std::uint32_t triple = (static_cast<std::uint32_t>(v0) << 18u) |
                                     (static_cast<std::uint32_t>(v1) << 12u) |
                                     (static_cast<std::uint32_t>(v2) << 6u) |
                                     static_cast<std::uint32_t>(v3);
        out.push_back(static_cast<std::byte>((triple >> 16u) & 0xFFu));
        out.push_back(static_cast<std::byte>((triple >> 8u) & 0xFFu));
        out.push_back(static_cast<std::byte>(triple & 0xFFu));
    }

    if (rem == 2) {
        const auto v0 = base64_internal::url_decode_table[static_cast<unsigned char>(input[full_limit])];
        const auto v1 = base64_internal::url_decode_table[static_cast<unsigned char>(input[full_limit + 1])];
        if ((v0 | v1) > 63u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64URL character"});
        }
        if ((v1 & 0x0Fu) != 0u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Non-canonical Base64URL trailing bits"});
        }
        out.push_back(static_cast<std::byte>((v0 << 2u) | (v1 >> 4u)));
    } else if (rem == 3) {
        const auto v0 = base64_internal::url_decode_table[static_cast<unsigned char>(input[full_limit])];
        const auto v1 = base64_internal::url_decode_table[static_cast<unsigned char>(input[full_limit + 1])];
        const auto v2 = base64_internal::url_decode_table[static_cast<unsigned char>(input[full_limit + 2])];
        if ((v0 | v1 | v2) > 63u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid Base64URL character"});
        }
        if ((v2 & 0x03u) != 0u) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Non-canonical Base64URL trailing bits"});
        }
        out.push_back(static_cast<std::byte>((v0 << 2u) | (v1 >> 4u)));
        out.push_back(static_cast<std::byte>(((v1 & 0x0Fu) << 4u) | (v2 >> 2u)));
    }

    return out;
}

} // namespace synapse::detail

namespace synapse {

inline std::expected<std::vector<std::byte>, sdk_error> from_base64(std::string_view input) {
    return detail::decode_base64(input);
}

} // namespace synapse

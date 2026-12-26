#pragma once

#include <synapse/detail/base64.hpp>
#include <synapse/errors.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace synapse::detail {

enum class list_method : std::uint8_t {
    tools = 1,
    resources = 2,
    resource_templates = 3,
    prompts = 4
};

struct decoded_cursor {
    list_method method;
    std::uint64_t generation;
    std::uint64_t offset;
};

struct page_slice {
    std::size_t begin;
    std::size_t end;
    std::optional<std::string> next_cursor = std::nullopt;
};

inline constexpr std::size_t cursor_raw_bytes = 24;
inline constexpr std::size_t cursor_encoded_chars = 32;

namespace pagination_internal {

inline constexpr std::byte magic_byte_0{0x53}; // 'S'
inline constexpr std::byte magic_byte_1{0x43}; // 'C'
inline constexpr std::byte cursor_version{1};

inline constexpr bool valid_list_method(list_method method) noexcept {
    return method == list_method::tools ||
           method == list_method::resources ||
           method == list_method::resource_templates ||
           method == list_method::prompts;
}

inline constexpr std::array<std::uint32_t, 256> make_crc32_ieee_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256u; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            if ((crc & 1u) != 0u) {
                crc = (crc >> 1u) ^ 0xEDB88320u;
            } else {
                crc >>= 1u;
            }
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr auto crc32_ieee_table = make_crc32_ieee_table();

inline constexpr void write_be32(std::span<std::byte, 4> dst, std::uint32_t value) noexcept {
    dst[0] = static_cast<std::byte>((value >> 24u) & 0xFFu);
    dst[1] = static_cast<std::byte>((value >> 16u) & 0xFFu);
    dst[2] = static_cast<std::byte>((value >> 8u) & 0xFFu);
    dst[3] = static_cast<std::byte>(value & 0xFFu);
}

inline constexpr std::uint32_t read_be32(std::span<const std::byte, 4> src) noexcept {
    return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[0])) << 24u) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[1])) << 16u) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[2])) << 8u) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(src[3]));
}

inline constexpr void write_be64(std::span<std::byte, 8> dst, std::uint64_t value) noexcept {
    for (std::size_t i = 0; i < 8; ++i) {
        const auto shift = static_cast<unsigned>((7 - i) * 8);
        dst[i] = static_cast<std::byte>((value >> shift) & 0xFFu);
    }
}

inline constexpr std::uint64_t read_be64(std::span<const std::byte, 8> src) noexcept {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value = (value << 8u) | static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(src[i]));
    }
    return value;
}

} // namespace pagination_internal

inline constexpr std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::byte byte : data) {
        const auto index = static_cast<std::uint8_t>((crc ^ std::to_integer<std::uint8_t>(byte)) & 0xFFu);
        crc = (crc >> 8u) ^ pagination_internal::crc32_ieee_table[index];
    }
    return crc ^ 0xFFFFFFFFu;
}

inline std::expected<std::string, sdk_error> encode_cursor(
    list_method method,
    std::uint64_t offset,
    std::uint64_t generation = 0) {
    if (!pagination_internal::valid_list_method(method)) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid pagination list method"});
    }
    if (offset == 0) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Pagination cursor offset must be non-zero"});
    }

    std::array<std::byte, cursor_raw_bytes> raw{};
    raw[0] = pagination_internal::magic_byte_0;
    raw[1] = pagination_internal::magic_byte_1;
    raw[2] = pagination_internal::cursor_version;
    raw[3] = static_cast<std::byte>(static_cast<std::uint8_t>(method));
    pagination_internal::write_be64(std::span<std::byte, 8>(raw.data() + 4, 8), generation);
    pagination_internal::write_be64(std::span<std::byte, 8>(raw.data() + 12, 8), offset);
    const std::uint32_t checksum = crc32_ieee(std::span<const std::byte>(raw.data(), 20));
    pagination_internal::write_be32(std::span<std::byte, 4>(raw.data() + 20, 4), checksum);

    return encode_base64url_nopad(raw);
}

inline std::expected<decoded_cursor, sdk_error> decode_cursor(
    std::string_view token,
    list_method expected_method,
    std::uint64_t expected_generation = 0) {
    if (!pagination_internal::valid_list_method(expected_method)) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid expected pagination list method"});
    }
    if (token.size() != cursor_encoded_chars) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid pagination cursor length"});
    }

    const auto decoded = decode_base64url_nopad(token);
    if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
    }
    if (decoded->size() != cursor_raw_bytes) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid pagination cursor payload size"});
    }

    const std::span<const std::byte> raw(*decoded);
    if (raw[0] != pagination_internal::magic_byte_0 || raw[1] != pagination_internal::magic_byte_1) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid pagination cursor magic"});
    }
    if (raw[2] != pagination_internal::cursor_version) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Unsupported pagination cursor version"});
    }

    const std::uint32_t expected_crc = crc32_ieee(raw.subspan(0, 20));
    const std::uint32_t actual_crc = pagination_internal::read_be32(std::span<const std::byte, 4>(raw.data() + 20, 4));
    if (actual_crc != expected_crc) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid pagination cursor checksum"});
    }

    const auto method = static_cast<list_method>(std::to_integer<std::uint8_t>(raw[3]));
    if (!pagination_internal::valid_list_method(method) || method != expected_method) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Pagination cursor method mismatch"});
    }

    const std::uint64_t generation = pagination_internal::read_be64(std::span<const std::byte, 8>(raw.data() + 4, 8));
    if (generation != expected_generation) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Pagination cursor generation mismatch"});
    }

    const std::uint64_t offset = pagination_internal::read_be64(std::span<const std::byte, 8>(raw.data() + 12, 8));
    if (offset == 0) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid pagination cursor offset"});
    }

    return decoded_cursor{method, generation, offset};
}

inline std::expected<page_slice, sdk_error> paginate_static(
    std::size_t total_items,
    std::optional<std::size_t> page_size,
    std::optional<std::string_view> cursor,
    list_method method,
    std::uint64_t generation = 0) {
    if (!page_size.has_value()) {
        if (cursor.has_value()) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema,
                                             "Cursor is not allowed when pagination is disabled"});
        }
        return page_slice{0, total_items, std::nullopt};
    }

    if (*page_size == 0) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Pagination page size must be non-zero"});
    }
    if (!pagination_internal::valid_list_method(method)) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, "Invalid pagination list method"});
    }

    std::size_t begin = 0;
    if (cursor.has_value()) {
        const auto decoded = decode_cursor(*cursor, method, generation);
        if (!decoded.has_value()) {
            return std::unexpected(decoded.error());
        }
        if (decoded->offset >= static_cast<std::uint64_t>(total_items)) {
            return std::unexpected(sdk_error{sdk_errc::invalid_schema,
                                             "Pagination cursor offset out of range"});
        }
        begin = static_cast<std::size_t>(decoded->offset);
    }

    const std::size_t end = begin + (std::min)(*page_size, total_items - begin);
    std::optional<std::string> next_cursor = std::nullopt;
    if (end < total_items) {
        auto encoded = encode_cursor(method, static_cast<std::uint64_t>(end), generation);
        if (!encoded.has_value()) {
            return std::unexpected(encoded.error());
        }
        next_cursor = std::move(*encoded);
    }

    return page_slice{begin, end, std::move(next_cursor)};
}

} // namespace synapse::detail

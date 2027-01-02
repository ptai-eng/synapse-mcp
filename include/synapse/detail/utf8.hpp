#pragma once

#include <cstddef>
#include <string_view>

namespace synapse::detail {

// Strict RFC 3629 UTF-8 validator (zero-alloc, O(N), noexcept).
// Allows C0 control characters (including embedded '\0') and DEL (0x7F),
// matching nlohmann::json::dump() acceptance semantics.
[[nodiscard]] inline bool valid_utf8(std::string_view text) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    const std::size_t n = text.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char b0 = bytes[i];
        if (b0 < 0x80) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            if ((b1 & 0xC0) != 0x80) return false;
            i += 2;
            continue;
        }
        if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            if ((b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0) {
                if (b1 < 0xA0 || b1 > 0xBF) return false;
            } else if (b0 == 0xED) {
                if (b1 < 0x80 || b1 > 0x9F) return false; // reject UTF-16 surrogates
            } else {
                if ((b1 & 0xC0) != 0x80) return false;
            }
            i += 3;
            continue;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            const unsigned char b3 = bytes[i + 3];
            if ((b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0) {
                if (b1 < 0x90 || b1 > 0xBF) return false;
            } else if (b0 == 0xF4) {
                if (b1 < 0x80 || b1 > 0x8F) return false; // reject > U+10FFFF
            } else {
                if ((b1 & 0xC0) != 0x80) return false;
            }
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

// Strict RFC 3629 UTF-8 text validator matching server_policy::valid_text:
// rejects C0 controls (< 0x20, including '\0') except TAB/LF/CR, and DEL (0x7F).
[[nodiscard]] inline bool valid_text_utf8(std::string_view text) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    const std::size_t n = text.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char b0 = bytes[i];
        if (b0 < 0x80) {
            if ((b0 < 0x20 && b0 != '\t' && b0 != '\n' && b0 != '\r') || b0 == 0x7F) {
                return false;
            }
            ++i;
            continue;
        }
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            if ((b1 & 0xC0) != 0x80) return false;
            i += 2;
            continue;
        }
        if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            if ((b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0) {
                if (b1 < 0xA0 || b1 > 0xBF) return false;
            } else if (b0 == 0xED) {
                if (b1 < 0x80 || b1 > 0x9F) return false;
            } else {
                if ((b1 & 0xC0) != 0x80) return false;
            }
            i += 3;
            continue;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            const unsigned char b3 = bytes[i + 3];
            if ((b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0) {
                if (b1 < 0x90 || b1 > 0xBF) return false;
            } else if (b0 == 0xF4) {
                if (b1 < 0x80 || b1 > 0x8F) return false;
            } else {
                if ((b1 & 0xC0) != 0x80) return false;
            }
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

} // namespace synapse::detail

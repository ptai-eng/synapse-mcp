#pragma once

#include <synapse/detail/base64.hpp>
#include <synapse/detail/uri.hpp>
#include <synapse/protocol.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace synapse::detail {

namespace mime_internal {

inline constexpr bool is_ascii_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

inline constexpr bool is_ascii_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

inline constexpr char ascii_tolower(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

inline constexpr bool ascii_iequals(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (ascii_tolower(lhs[i]) != ascii_tolower(rhs[i])) {
            return false;
        }
    }
    return true;
}

inline constexpr bool is_tchar(char ch) noexcept {
    if (is_ascii_alpha(ch) || is_ascii_digit(ch)) {
        return true;
    }
    switch (ch) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

inline constexpr bool is_printable_ascii(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return byte >= 0x20u && byte < 0x7Fu;
}

inline constexpr bool valid_icon_dim(std::string_view dim) noexcept {
    if (dim.empty() || dim.size() > 5) {
        return false;
    }
    if (dim[0] < '1' || dim[0] > '9') {
        return false;
    }
    for (std::size_t i = 1; i < dim.size(); ++i) {
        if (!is_ascii_digit(dim[i])) {
            return false;
        }
    }
    return true;
}

inline constexpr bool parse_two_digits(std::string_view text, std::size_t offset, int& out) noexcept {
    if (offset + 2 > text.size()) {
        return false;
    }
    const char d0 = text[offset];
    const char d1 = text[offset + 1];
    if (!is_ascii_digit(d0) || !is_ascii_digit(d1)) {
        return false;
    }
    out = (d0 - '0') * 10 + (d1 - '0');
    return true;
}

inline constexpr bool parse_four_digits(std::string_view text, std::size_t offset, int& out) noexcept {
    int hi = 0;
    int lo = 0;
    if (!parse_two_digits(text, offset, hi) || !parse_two_digits(text, offset + 2, lo)) {
        return false;
    }
    out = hi * 100 + lo;
    return true;
}

inline constexpr bool is_leap_year(int year) noexcept {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

inline constexpr int days_in_month(int year, int month) noexcept {
    switch (month) {
        case 1:
        case 3:
        case 5:
        case 7:
        case 8:
        case 10:
        case 12:
            return 31;
        case 4:
        case 6:
        case 9:
        case 11:
            return 30;
        case 2:
            return is_leap_year(year) ? 29 : 28;
        default:
            return 0;
    }
}

} // namespace mime_internal

inline bool valid_mime_type(std::string_view mime) noexcept {
    constexpr std::size_t max_mime_length = 256;
    if (mime.empty() || mime.size() > max_mime_length) {
        return false;
    }

    std::size_t pos = 0;
    while (pos < mime.size() && mime_internal::is_tchar(mime[pos])) {
        ++pos;
    }
    if (pos == 0 || pos >= mime.size() || mime[pos] != '/') {
        return false;
    }
    ++pos; // consume '/'

    const std::size_t subtype_start = pos;
    while (pos < mime.size() && mime_internal::is_tchar(mime[pos])) {
        ++pos;
    }
    if (pos == subtype_start) {
        return false;
    }

    while (pos < mime.size()) {
        while (pos < mime.size() && mime[pos] == ' ') {
            ++pos;
        }
        if (pos >= mime.size() || mime[pos] != ';') {
            return false;
        }
        ++pos; // consume ';'
        while (pos < mime.size() && mime[pos] == ' ') {
            ++pos;
        }
        if (pos >= mime.size()) {
            return false;
        }

        const std::size_t key_start = pos;
        while (pos < mime.size() && mime_internal::is_tchar(mime[pos])) {
            ++pos;
        }
        if (pos == key_start || pos >= mime.size() || mime[pos] != '=') {
            return false;
        }
        ++pos; // consume '='
        if (pos >= mime.size()) {
            return false;
        }

        if (mime[pos] == '"') {
            ++pos; // consume opening '"'
            bool closed = false;
            while (pos < mime.size()) {
                const char ch = mime[pos];
                if (!mime_internal::is_printable_ascii(ch)) {
                    return false;
                }
                if (ch == '\\') {
                    ++pos;
                    if (pos >= mime.size() || !mime_internal::is_printable_ascii(mime[pos])) {
                        return false;
                    }
                    ++pos;
                } else if (ch == '"') {
                    ++pos;
                    closed = true;
                    break;
                } else {
                    ++pos;
                }
            }
            if (!closed) {
                return false;
            }
        } else {
            const std::size_t val_start = pos;
            while (pos < mime.size() && mime_internal::is_tchar(mime[pos])) {
                ++pos;
            }
            if (pos == val_start) {
                return false;
            }
        }
    }

    return true;
}

inline bool mime_has_primary_type(std::string_view mime, std::string_view primary_lower) noexcept {
    if (!valid_mime_type(mime)) {
        return false;
    }
    const auto slash = mime.find('/');
    if (slash == std::string_view::npos) {
        return false;
    }
    return mime_internal::ascii_iequals(mime.substr(0, slash), primary_lower);
}

inline bool valid_icon_size(std::string_view size) noexcept {
    if (size == "any") {
        return true;
    }
    const auto sep = size.find('x');
    if (sep == std::string_view::npos) {
        return false;
    }
    return mime_internal::valid_icon_dim(size.substr(0, sep)) &&
           mime_internal::valid_icon_dim(size.substr(sep + 1));
}

inline bool valid_icon_src(std::string_view src, std::size_t max_icon_data_bytes) noexcept {
    if (src.empty()) {
        return false;
    }
    for (const char ch : src) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20u || byte >= 0x7Fu) {
            return false;
        }
    }

    const auto colon = src.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return false;
    }
    const std::string_view scheme = src.substr(0, colon);
    const std::string_view rest = src.substr(colon + 1);

    if (mime_internal::ascii_iequals(scheme, "https") || mime_internal::ascii_iequals(scheme, "http")) {
        if (!rest.starts_with("//") || !valid_resource_uri(src)) {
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

    if (mime_internal::ascii_iequals(scheme, "data")) {
        const auto comma = rest.find(',');
        if (comma == std::string_view::npos) {
            return false;
        }
        const std::string_view meta = rest.substr(0, comma);
        const std::string_view payload = rest.substr(comma + 1);

        constexpr std::string_view base64_marker = ";base64";
        if (meta.size() <= base64_marker.size()) {
            return false;
        }
        const std::string_view marker = meta.substr(meta.size() - base64_marker.size());
        if (!mime_internal::ascii_iequals(marker, base64_marker)) {
            return false;
        }
        const std::string_view media_type = meta.substr(0, meta.size() - base64_marker.size());
        if (!mime_has_primary_type(media_type, "image")) {
            return false;
        }

        if (payload.size() > base64_encoded_size(max_icon_data_bytes)) {
            return false;
        }
        const auto decoded_size = base64_internal::standard_decoded_size_if_valid(payload);
        return decoded_size.has_value() && *decoded_size <= max_icon_data_bytes;
    }

    return false;
}

inline bool valid_icon(const icon& value, std::size_t max_icon_data_bytes) noexcept {
    if (!valid_icon_src(value.src, max_icon_data_bytes)) {
        return false;
    }
    if (value.mimeType.has_value() && !mime_has_primary_type(*value.mimeType, "image")) {
        return false;
    }
    for (const auto& sz : value.sizes) {
        if (!valid_icon_size(sz)) {
            return false;
        }
    }
    if (value.theme.has_value()) {
        if (*value.theme != icon_theme::light && *value.theme != icon_theme::dark) {
            return false;
        }
    }
    return true;
}

inline bool valid_iso8601_timestamp(std::string_view ts) noexcept {
    // Minimum: YYYY-MM-DDTHH:MM:SSZ (20 chars)
    if (ts.size() < 20) {
        return false;
    }
    if (ts[4] != '-' || ts[7] != '-' || ts[10] != 'T' || ts[13] != ':' || ts[16] != ':') {
        return false;
    }

    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (!mime_internal::parse_four_digits(ts, 0, year) ||
        !mime_internal::parse_two_digits(ts, 5, month) ||
        !mime_internal::parse_two_digits(ts, 8, day) ||
        !mime_internal::parse_two_digits(ts, 11, hour) ||
        !mime_internal::parse_two_digits(ts, 14, minute) ||
        !mime_internal::parse_two_digits(ts, 17, second)) {
        return false;
    }

    if (month < 1 || month > 12) {
        return false;
    }
    const int max_day = mime_internal::days_in_month(year, month);
    if (day < 1 || day > max_day) {
        return false;
    }
    if (hour > 23 || minute > 59 || second > 60) {
        return false;
    }

    std::size_t pos = 19;
    if (ts[pos] == '.') {
        ++pos;
        const std::size_t frac_start = pos;
        while (pos < ts.size() && mime_internal::is_ascii_digit(ts[pos])) {
            ++pos;
        }
        if (pos == frac_start || pos >= ts.size()) {
            return false;
        }
    }

    if (ts[pos] == 'Z' || ts[pos] == 'z') {
        return pos + 1 == ts.size();
    }
    if (ts[pos] == '+' || ts[pos] == '-') {
        if (pos + 6 != ts.size() || ts[pos + 3] != ':') {
            return false;
        }
        int tz_hour = 0;
        int tz_minute = 0;
        if (!mime_internal::parse_two_digits(ts, pos + 1, tz_hour) ||
            !mime_internal::parse_two_digits(ts, pos + 4, tz_minute)) {
            return false;
        }
        return tz_hour <= 23 && tz_minute <= 59;
    }

    return false;
}

inline bool valid_content_annotations(const content_annotations& value) noexcept {
    for (const auto audience_role : value.audience) {
        if (audience_role != role::user && audience_role != role::assistant) {
            return false;
        }
    }
    if (value.priority.has_value()) {
        const double priority = *value.priority;
        if (!std::isfinite(priority) || priority < 0.0 || priority > 1.0) {
            return false;
        }
    }
    if (value.lastModified.has_value()) {
        if (!valid_iso8601_timestamp(*value.lastModified)) {
            return false;
        }
    }
    return true;
}

} // namespace synapse::detail

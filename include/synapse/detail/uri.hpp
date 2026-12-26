#pragma once

#include <cstddef>
#include <string_view>

namespace synapse::detail {

// RFC 3986 absolute URI syntax, including custom schemes. Validates
// encoded octets without decoding, normalizing or resolving identity.
inline bool valid_resource_uri(std::string_view uri) noexcept {
    const auto alpha = [](char ch) noexcept {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    };
    const auto digit = [](char ch) noexcept {
        return ch >= '0' && ch <= '9';
    };
    const auto hex = [&](char ch) noexcept {
        return digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    };
    const auto unreserved = [&](char ch) noexcept {
        return alpha(ch) || digit(ch) || std::string_view("-._~").find(ch) != std::string_view::npos;
    };
    const auto component = [&](std::string_view text, std::string_view extra) noexcept {
        for (std::size_t i = 0; i < text.size(); ++i) {
            const auto ch = text[i];
            if (ch == '%') {
                if (text.size() - i < 3 || !hex(text[i + 1]) || !hex(text[i + 2])) return false;
                i += 2;
            } else if (!unreserved(ch) &&
                       std::string_view("!$&'()*+,;=").find(ch) == std::string_view::npos &&
                       extra.find(ch) == std::string_view::npos) {
                return false;
            }
        }
        return true;
    };

    const auto colon = uri.find(':');
    if (colon == std::string_view::npos || colon == 0 || !alpha(uri.front())) return false;
    for (const auto ch : uri.substr(1, colon - 1)) {
        if (!alpha(ch) && !digit(ch) && ch != '+' && ch != '-' && ch != '.') return false;
    }

    auto rest = uri.substr(colon + 1);
    if (const auto hash = rest.find('#'); hash != std::string_view::npos) {
        if (!component(rest.substr(hash + 1), ":@/?")) return false;
        rest = rest.substr(0, hash);
    }
    if (const auto query = rest.find('?'); query != std::string_view::npos) {
        if (!component(rest.substr(query + 1), ":@/?")) return false;
        rest = rest.substr(0, query);
    }
    if (rest.starts_with("//")) {
        rest.remove_prefix(2);
        const auto slash = rest.find('/');
        auto authority = rest.substr(0, slash);
        rest = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
        if (const auto at = authority.find('@'); at != std::string_view::npos) {
            if (!component(authority.substr(0, at), ":")) return false;
            authority.remove_prefix(at + 1);
        }
        std::string_view port;
        if (authority.starts_with('[')) {
            const auto end = authority.find(']');
            if (end == std::string_view::npos) return false;
            const auto address = authority.substr(1, end - 1);
            if (address.starts_with('v') || address.starts_with('V')) {
                const auto dot = address.find('.');
                if (dot == std::string_view::npos || dot < 2 || dot + 1 == address.size()) return false;
                for (const auto ch : address.substr(1, dot - 1)) {
                    if (!hex(ch)) return false;
                }
                // IPvFuture permits unreserved, sub-delims and colon, but no pct-encoding.
                if (address.substr(dot + 1).find('%') != std::string_view::npos ||
                    !component(address.substr(dot + 1), ":")) {
                    return false;
                }
            } else {
                const auto compression = address.find("::");
                if (compression != std::string_view::npos &&
                    address.find("::", compression + 2) != std::string_view::npos) {
                    return false;
                }
                int groups = 0;
                const auto count_groups = [&](std::string_view part, bool tail) noexcept {
                    while (!part.empty()) {
                        const auto separator = part.find(':');
                        const auto group = part.substr(0, separator);
                        if (group.empty()) return false;
                        if (group.find('.') != std::string_view::npos) {
                            if (!tail || separator != std::string_view::npos) return false;
                            auto ipv4 = group;
                            for (int i = 0; i < 4; ++i) {
                                const auto dot = ipv4.find('.');
                                const auto octet = ipv4.substr(0, dot);
                                if (octet.empty() || octet.size() > 3 ||
                                    (octet.size() > 1 && octet.front() == '0')) {
                                    return false;
                                }
                                int value = 0;
                                for (const auto ch : octet) {
                                    if (!digit(ch)) return false;
                                    value = value * 10 + (ch - '0');
                                }
                                if (value > 255 || (i < 3) != (dot != std::string_view::npos)) return false;
                                if (dot != std::string_view::npos) ipv4.remove_prefix(dot + 1);
                            }
                            groups += 2;
                        } else {
                            if (group.size() > 4) return false;
                            for (const auto ch : group) {
                                if (!hex(ch)) return false;
                            }
                            ++groups;
                        }
                        if (groups > 8) return false;
                        if (separator == std::string_view::npos) break;
                        part.remove_prefix(separator + 1);
                        if (part.empty()) return false;
                    }
                    return true;
                };
                if (compression == std::string_view::npos) {
                    if (!count_groups(address, true) || groups != 8) return false;
                } else if (!count_groups(address.substr(0, compression), false) ||
                           !count_groups(address.substr(compression + 2), true) || groups >= 8) {
                    return false;
                }
            }
            const auto suffix = authority.substr(end + 1);
            if (!suffix.empty()) {
                if (suffix.front() != ':') return false;
                port = suffix.substr(1);
            }
        } else {
            const auto separator = authority.find(':');
            if (!component(authority.substr(0, separator), "")) return false;
            if (separator != std::string_view::npos) port = authority.substr(separator + 1);
        }
        for (const auto ch : port) {
            if (!digit(ch)) return false;
        }
    }
    return component(rest, ":@/");
}

} // namespace synapse::detail

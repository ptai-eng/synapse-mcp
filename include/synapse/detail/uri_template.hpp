#pragma once

#include <synapse/detail/uri.hpp>
#include <synapse/errors.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace synapse::detail {

inline constexpr std::size_t max_uri_template_bytes = 4096;
inline constexpr std::size_t max_uri_template_expressions = 32;
inline constexpr std::size_t max_uri_template_variables = 32;
inline constexpr std::size_t max_uri_template_match_bytes = 8192;

namespace uri_template_impl {

struct ascii_set {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;

    constexpr void set(char ch) noexcept {
        const auto u = static_cast<unsigned char>(ch);
        if (u < 64u) {
            lo |= (std::uint64_t{1} << u);
        } else if (u < 128u) {
            hi |= (std::uint64_t{1} << (u - 64u));
        }
    }

    constexpr void clear(char ch) noexcept {
        const auto u = static_cast<unsigned char>(ch);
        if (u < 64u) {
            lo &= ~(std::uint64_t{1} << u);
        } else if (u < 128u) {
            hi &= ~(std::uint64_t{1} << (u - 64u));
        }
    }

    [[nodiscard]] constexpr bool contains(char ch) const noexcept {
        const auto u = static_cast<unsigned char>(ch);
        if (u < 64u) {
            return (lo & (std::uint64_t{1} << u)) != 0u;
        }
        if (u < 128u) {
            return (hi & (std::uint64_t{1} << (u - 64u))) != 0u;
        }
        return false;
    }

    constexpr void add_chars(std::string_view chars) noexcept {
        for (const char ch : chars) {
            set(ch);
        }
    }
};

[[nodiscard]] constexpr bool is_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

[[nodiscard]] constexpr bool is_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] constexpr bool is_hex(char ch) noexcept {
    return is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

[[nodiscard]] constexpr unsigned hex_nibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return static_cast<unsigned>(ch - '0');
    }
    if (ch >= 'a' && ch <= 'f') {
        return static_cast<unsigned>(ch - 'a' + 10);
    }
    return static_cast<unsigned>(ch - 'A' + 10);
}

[[nodiscard]] constexpr bool is_printable_ascii(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return byte > 0x20u && byte < 0x7Fu;
}

[[nodiscard]] constexpr ascii_set make_unreserved_set() noexcept {
    ascii_set set;
    for (char ch = 'a'; ch <= 'z'; ++ch) {
        set.set(ch);
    }
    for (char ch = 'A'; ch <= 'Z'; ++ch) {
        set.set(ch);
    }
    for (char ch = '0'; ch <= '9'; ++ch) {
        set.set(ch);
    }
    set.add_chars("-._~");
    return set;
}

[[nodiscard]] constexpr ascii_set make_reserved_set() noexcept {
    ascii_set set = make_unreserved_set();
    set.add_chars(":/?#[]@!$&'()*+,;=");
    return set;
}

[[nodiscard]] constexpr ascii_set make_fragment_set() noexcept {
    ascii_set set = make_unreserved_set();
    set.add_chars("!$&'()*+,;=:@/?");
    return set;
}

inline constexpr ascii_set k_unreserved_set = make_unreserved_set();
inline constexpr ascii_set k_reserved_set = make_reserved_set();
inline constexpr ascii_set k_fragment_set = make_fragment_set();

enum class template_op {
    simple,
    reserved,
    fragment,
    label,
    path,
    param,
    query,
    query_cont
};

struct op_spec {
    char first = '\0';
    char sep = ',';
    bool named = false;
    bool allow_bare_empty = false;
};

[[nodiscard]] constexpr op_spec spec_for(template_op op) noexcept {
    switch (op) {
        case template_op::simple:
        case template_op::reserved:
            return {'\0', ',', false, false};
        case template_op::fragment:
            return {'#', ',', false, false};
        case template_op::label:
            return {'.', '.', false, false};
        case template_op::path:
            return {'/', '/', false, false};
        case template_op::param:
            return {';', ';', true, true};
        case template_op::query:
            return {'?', '&', true, false};
        case template_op::query_cont:
            return {'&', '&', true, false};
    }
    return {'\0', ',', false, false};
}

[[nodiscard]] inline bool valid_literal_pct(std::string_view text) noexcept {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%') {
            if (text.size() - i < 3 || !is_hex(text[i + 1]) || !is_hex(text[i + 2])) {
                return false;
            }
            i += 2;
        }
    }
    return true;
}

[[nodiscard]] inline bool valid_varname(std::string_view name) noexcept {
    if (name.empty() || name.front() == '.' || name.back() == '.') {
        return false;
    }
    bool prev_dot = false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char ch = name[i];
        if (ch == '.') {
            if (prev_dot) {
                return false;
            }
            prev_dot = true;
            continue;
        }
        prev_dot = false;
        if (ch == '%') {
            if (name.size() - i < 3 || !is_hex(name[i + 1]) || !is_hex(name[i + 2])) {
                return false;
            }
            i += 2;
        } else if (!is_alpha(ch) && !is_digit(ch) && ch != '_') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::string percent_decode(std::string_view encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '%' && encoded.size() - i >= 3 &&
            is_hex(encoded[i + 1]) && is_hex(encoded[i + 2])) {
            const unsigned byte = (hex_nibble(encoded[i + 1]) << 4u) | hex_nibble(encoded[i + 2]);
            out.push_back(static_cast<char>(byte));
            i += 2;
        } else {
            out.push_back(encoded[i]);
        }
    }
    return out;
}

[[nodiscard]] inline std::vector<std::size_t> build_kmp_pi(std::string_view pattern) {
    std::vector<std::size_t> pi(pattern.size(), 0);
    std::size_t k = 0;
    for (std::size_t i = 1; i < pattern.size(); ++i) {
        while (k > 0 && pattern[i] != pattern[k]) {
            k = pi[k - 1];
        }
        if (pattern[i] == pattern[k]) {
            ++k;
        }
        pi[i] = k;
    }
    return pi;
}

enum class step_kind {
    literal,
    unnamed_var,
    named_group
};

struct match_step {
    step_kind kind = step_kind::literal;
    std::string literal_text;
    std::vector<std::size_t> kmp_pi;
    char prefix = '\0';
    char sep = '\0';
    bool allow_bare_empty = false;
    ascii_set allowed;
    std::size_t var_index = 0;
    std::size_t layer_offset = 0;
    std::vector<std::size_t> group_var_indices;
};

inline constexpr std::uint16_t k_unreach = 0xFFFFu;
inline constexpr std::uint16_t k_pos_mask = 0x3FFFu;
inline constexpr std::uint16_t k_flag_matched = 0x8000u;
inline constexpr std::uint16_t k_flag_first = 0x4000u;

static_assert(max_uri_template_match_bytes < k_pos_mask,
              "max_uri_template_match_bytes must fit strictly below 14-bit sentinel");

[[nodiscard]] inline std::unexpected<sdk_error> invalid_template(std::string message) {
    return std::unexpected(sdk_error{sdk_errc::invalid_schema, std::move(message)});
}

} // namespace uri_template_impl

class compiled_uri_template {
public:
    compiled_uri_template() = default;

    [[nodiscard]] const std::string& raw() const noexcept {
        return raw_;
    }

    [[nodiscard]] const std::vector<std::string>& variable_names() const noexcept {
        return variable_names_;
    }

    [[nodiscard]] bool has_variable(std::string_view name) const noexcept {
        for (const auto& existing : variable_names_) {
            if (existing == name) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::optional<std::map<std::string, std::string>> match(std::string_view uri) const {
        using namespace uri_template_impl;

        if (raw_.empty() || uri.size() > max_uri_template_match_bytes || !valid_resource_uri(uri)) {
            return std::nullopt;
        }

        const std::size_t n = uri.size();
        const std::size_t stride = n + 1;
        const char* const uri_data = uri.data();
        std::vector<std::uint8_t> curr_reach(stride, 0);
        std::vector<std::uint8_t> next_reach(stride, 0);
        std::vector<std::uint16_t> layers(variable_names_.size() * stride);
        if (!layers.empty()) {
            std::memset(layers.data(), 0xFF, layers.size() * sizeof(std::uint16_t));
        }

        curr_reach[0] = 1;

        for (const auto& step : steps_) {
            const std::uint8_t* const curr = curr_reach.data();
            std::uint8_t* const next = next_reach.data();
            std::memset(next, 0, stride);
            bool any_reached = false;

            if (step.kind == step_kind::literal) {
                const std::size_t m = step.literal_text.size();
                if (m == 1) {
                    const char target = step.literal_text[0];
                    for (std::size_t p = 0; p < n; ++p) {
                        if (curr[p] != 0 && uri_data[p] == target) {
                            next[p + 1] = 1;
                            any_reached = true;
                        }
                    }
                } else if (m <= n) {
                    const char* const pat = step.literal_text.data();
                    const std::size_t* const pi = step.kmp_pi.data();
                    std::size_t matched = 0;
                    for (std::size_t i = 0; i < n; ++i) {
                        const char ch = uri_data[i];
                        while (matched > 0 && ch != pat[matched]) {
                            matched = pi[matched - 1];
                        }
                        if (ch == pat[matched]) {
                            ++matched;
                            if (matched == m) {
                                const std::size_t start_pos = i + 1 - m;
                                if (curr[start_pos] != 0) {
                                    next[i + 1] = 1;
                                    any_reached = true;
                                }
                                matched = pi[matched - 1];
                            }
                        }
                    }
                }
            } else if (step.kind == step_kind::unnamed_var) {
                std::uint16_t* const layer = layers.data() + step.layer_offset * stride;
                const std::uint64_t allow_lo = step.allowed.lo;
                const std::uint64_t allow_hi = step.allowed.hi;
                std::uint16_t active_start = k_unreach;

                if (step.prefix == '\0') {
                    for (std::size_t i = 0; i < n;) {
                        if (curr[i] != 0 && active_start == k_unreach) {
                            active_start = static_cast<std::uint16_t>(i);
                        }
                        const char ch = uri_data[i];
                        const bool is_pct = (ch == '%' && n - i >= 3);
                        const std::size_t atom_len = is_pct ? 3 : 1;
                        if (active_start != k_unreach) {
                            const auto u = static_cast<unsigned char>(ch);
                            const bool ok = is_pct ||
                                (u < 64u ? ((allow_lo & (std::uint64_t{1} << u)) != 0u)
                                         : (u < 128u && ((allow_hi & (std::uint64_t{1} << (u - 64u))) != 0u)));
                            if (ok) {
                                const std::size_t end_pos = i + atom_len;
                                next[end_pos] = 1;
                                layer[end_pos] = active_start;
                                any_reached = true;
                            } else {
                                active_start = k_unreach;
                            }
                        }
                        i += atom_len;
                    }
                } else {
                    const char prefix = step.prefix;
                    for (std::size_t i = 0; i < n;) {
                        const char ch = uri_data[i];
                        const bool is_pct = (ch == '%' && n - i >= 3);
                        const std::size_t atom_len = is_pct ? 3 : 1;
                        if (active_start != k_unreach) {
                            const auto u = static_cast<unsigned char>(ch);
                            const bool ok = is_pct ||
                                (u < 64u ? ((allow_lo & (std::uint64_t{1} << u)) != 0u)
                                         : (u < 128u && ((allow_hi & (std::uint64_t{1} << (u - 64u))) != 0u)));
                            if (ok) {
                                const std::size_t end_pos = i + atom_len;
                                next[end_pos] = 1;
                                layer[end_pos] = active_start;
                                any_reached = true;
                            } else {
                                active_start = k_unreach;
                            }
                        }
                        if (!is_pct && curr[i] != 0 && ch == prefix &&
                            active_start == k_unreach) {
                            active_start = static_cast<std::uint16_t>(i);
                        }
                        i += atom_len;
                    }
                }
            } else {
                const std::size_t group_size = step.group_var_indices.size();
                constexpr std::uint64_t unres_lo = k_unreserved_set.lo;
                constexpr std::uint64_t unres_hi = k_unreserved_set.hi;
                for (std::size_t j = 0; j < group_size; ++j) {
                    const std::string& name = variable_names_[step.group_var_indices[j]];
                    const std::size_t name_len = name.size();
                    const char* const name_data = name.data();
                    std::uint16_t* const layer = layers.data() + (step.layer_offset + j) * stride;
                    const std::uint16_t* const prev_layer =
                        j > 0 ? (layers.data() + (step.layer_offset + j - 1) * stride) : nullptr;

                    if (prev_layer != nullptr) {
                        for (std::size_t q = 0; q <= n; ++q) {
                            if (prev_layer[q] != k_unreach) {
                                layer[q] = static_cast<std::uint16_t>(q);
                            }
                        }
                    }

                    const auto scan_named = [&](std::size_t p, char delim, bool is_first) {
                        if (p >= n || uri_data[p] != delim) {
                            return;
                        }
                        const std::size_t name_start = p + 1;
                        if (n - name_start < name_len ||
                            std::memcmp(uri_data + name_start, name_data, name_len) != 0) {
                            return;
                        }
                        const std::size_t after_name = name_start + name_len;
                        const std::uint16_t tag = static_cast<std::uint16_t>(
                            k_flag_matched | (is_first ? k_flag_first : 0u) |
                            static_cast<std::uint16_t>(p));
                        if (step.allow_bare_empty) {
                            layer[after_name] = tag;
                        }
                        if (after_name < n && uri_data[after_name] == '=') {
                            std::size_t cur = after_name + 1;
                            layer[cur] = tag;
                            while (cur < n) {
                                const char ch = uri_data[cur];
                                if (ch == '%') {
                                    if (n - cur < 3) {
                                        break;
                                    }
                                    cur += 3;
                                    layer[cur] = tag;
                                } else {
                                    const auto u = static_cast<unsigned char>(ch);
                                    const bool ok = (u < 64u)
                                        ? ((unres_lo & (std::uint64_t{1} << u)) != 0u)
                                        : (u < 128u && ((unres_hi & (std::uint64_t{1} << (u - 64u))) != 0u));
                                    if (!ok) {
                                        break;
                                    }
                                    ++cur;
                                    layer[cur] = tag;
                                }
                            }
                        }
                    };

                    for (std::size_t p = 0; p < n; ++p) {
                        if (curr[p] != 0) {
                            scan_named(p, step.prefix, true);
                        }
                    }
                    if (prev_layer != nullptr) {
                        for (std::size_t p = 0; p < n; ++p) {
                            if (prev_layer[p] != k_unreach) {
                                scan_named(p, step.sep, false);
                            }
                        }
                    }
                }

                const std::uint16_t* const last_layer =
                    layers.data() + (step.layer_offset + group_size - 1) * stride;
                for (std::size_t q = 0; q <= n; ++q) {
                    if (curr[q] != 0 || last_layer[q] != k_unreach) {
                        next[q] = 1;
                        any_reached = true;
                    }
                }
            }

            if (!any_reached) {
                return std::nullopt;
            }
            curr_reach.swap(next_reach);
        }

        if (curr_reach[n] == 0) {
            return std::nullopt;
        }

        std::map<std::string, std::string> result;
        std::size_t q = n;

        for (std::size_t s = steps_.size(); s-- > 0;) {
            const auto& step = steps_[s];
            if (step.kind == step_kind::literal) {
                if (q < step.literal_text.size()) {
                    return std::nullopt;
                }
                q -= step.literal_text.size();
            } else if (step.kind == step_kind::unnamed_var) {
                const std::uint16_t* const layer = layers.data() + step.layer_offset * stride;
                const std::uint16_t from = layer[q];
                if (from == k_unreach || from > q) {
                    return std::nullopt;
                }
                const std::size_t val_start = static_cast<std::size_t>(from) + (step.prefix != '\0' ? 1 : 0);
                if (val_start > q) {
                    return std::nullopt;
                }
                result.emplace(variable_names_[step.var_index],
                               percent_decode(uri.substr(val_start, q - val_start)));
                q = from;
            } else {
                const std::size_t group_size = step.group_var_indices.size();
                const std::uint16_t* const last_layer =
                    layers.data() + (step.layer_offset + group_size - 1) * stride;
                if (last_layer[q] == k_unreach) {
                    continue;
                }
                for (std::size_t j = group_size; j-- > 0;) {
                    const std::uint16_t* const layer = layers.data() + (step.layer_offset + j) * stride;
                    const std::uint16_t cell = layer[q];
                    if (cell == k_unreach) {
                        return std::nullopt;
                    }
                    if ((cell & k_flag_matched) == 0u) {
                        continue;
                    }
                    const std::size_t from = static_cast<std::size_t>(cell & k_pos_mask);
                    const bool is_first = (cell & k_flag_first) != 0u;
                    const std::string& name = variable_names_[step.group_var_indices[j]];
                    const std::size_t after_name = from + 1 + name.size();
                    if (from > q || after_name > q) {
                        return std::nullopt;
                    }
                    std::string decoded;
                    if (after_name < q) {
                        if (uri[after_name] != '=') {
                            return std::nullopt;
                        }
                        decoded = percent_decode(uri.substr(after_name + 1, q - (after_name + 1)));
                    }
                    result.emplace(name, std::move(decoded));
                    q = from;
                    if (is_first) {
                        break;
                    }
                }
            }
        }

        if (q != 0) {
            return std::nullopt;
        }
        return result;
    }

private:
    friend std::expected<compiled_uri_template, sdk_error> compile_uri_template(std::string_view tmpl);

    std::string raw_;
    std::vector<std::string> variable_names_;
    std::vector<uri_template_impl::match_step> steps_;
};

[[nodiscard]] inline std::expected<compiled_uri_template, sdk_error>
compile_uri_template(std::string_view tmpl) {
    using namespace uri_template_impl;

    if (tmpl.empty()) {
        return invalid_template("URI template must not be empty");
    }
    if (tmpl.size() > max_uri_template_bytes) {
        return invalid_template("URI template exceeds maximum byte length");
    }
    for (const char ch : tmpl) {
        if (!is_printable_ascii(ch)) {
            return invalid_template("URI template contains control, whitespace, or non-ASCII characters");
        }
    }

    const std::size_t first_brace = tmpl.find('{');
    const std::string_view prefix_before_expr =
        first_brace == std::string_view::npos ? tmpl : tmpl.substr(0, first_brace);
    const std::size_t colon = prefix_before_expr.find(':');
    if (colon == std::string_view::npos || colon == 0 || !is_alpha(prefix_before_expr.front())) {
        return invalid_template("URI template must begin with a fixed RFC 3986 scheme literal");
    }
    for (std::size_t i = 1; i < colon; ++i) {
        const char ch = prefix_before_expr[i];
        if (!is_alpha(ch) && !is_digit(ch) && ch != '+' && ch != '-' && ch != '.') {
            return invalid_template("URI template contains invalid scheme character");
        }
    }

    struct parsed_token {
        bool is_expr = false;
        std::string literal;
        template_op op = template_op::simple;
        std::vector<std::size_t> var_indices;
        ascii_set allowed;
    };

    std::vector<parsed_token> tokens;
    std::vector<std::string> variable_names;
    std::size_t expr_count = 0;

    std::size_t pos = 0;
    while (pos < tmpl.size()) {
        if (tmpl[pos] == '}') {
            return invalid_template("URI template contains stray closing brace");
        }
        if (tmpl[pos] != '{') {
            std::size_t end = pos;
            while (end < tmpl.size() && tmpl[end] != '{' && tmpl[end] != '}') {
                ++end;
            }
            const std::string_view lit = tmpl.substr(pos, end - pos);
            if (!valid_literal_pct(lit)) {
                return invalid_template("URI template literal contains invalid percent-encoding");
            }
            parsed_token tok;
            tok.is_expr = false;
            tok.literal = std::string(lit);
            tokens.push_back(std::move(tok));
            pos = end;
            continue;
        }

        const std::size_t close = tmpl.find('}', pos + 1);
        if (close == std::string_view::npos) {
            return invalid_template("URI template contains unclosed expression brace");
        }
        const std::string_view body = tmpl.substr(pos + 1, close - (pos + 1));
        if (body.empty()) {
            return invalid_template("URI template contains empty expression");
        }
        if (body.find('{') != std::string_view::npos) {
            return invalid_template("URI template contains nested opening brace");
        }

        ++expr_count;
        if (expr_count > max_uri_template_expressions) {
            return invalid_template("URI template exceeds maximum expression count");
        }

        template_op op = template_op::simple;
        std::string_view varlist = body;
        const char lead = body.front();
        if (lead == '+') {
            op = template_op::reserved;
            varlist.remove_prefix(1);
        } else if (lead == '#') {
            op = template_op::fragment;
            varlist.remove_prefix(1);
        } else if (lead == '.') {
            op = template_op::label;
            varlist.remove_prefix(1);
        } else if (lead == '/') {
            op = template_op::path;
            varlist.remove_prefix(1);
        } else if (lead == ';') {
            op = template_op::param;
            varlist.remove_prefix(1);
        } else if (lead == '?') {
            op = template_op::query;
            varlist.remove_prefix(1);
        } else if (lead == '&') {
            op = template_op::query_cont;
            varlist.remove_prefix(1);
        } else if (!is_alpha(lead) && !is_digit(lead) && lead != '_' && lead != '%') {
            return invalid_template("URI template contains unsupported or reserved operator");
        }

        if (varlist.empty()) {
            return invalid_template("URI template expression has no variables");
        }

        parsed_token tok;
        tok.is_expr = true;
        tok.op = op;

        std::size_t vpos = 0;
        while (true) {
            const std::size_t comma = varlist.find(',', vpos);
            const std::string_view varspec =
                comma == std::string_view::npos
                    ? varlist.substr(vpos)
                    : varlist.substr(vpos, comma - vpos);
            if (varspec.empty()) {
                return invalid_template("URI template expression contains empty variable spec");
            }
            if (varspec.find('*') != std::string_view::npos ||
                varspec.find(':') != std::string_view::npos) {
                return invalid_template("URI template Level 4 modifiers (* and :N) are not supported");
            }
            if (!valid_varname(varspec)) {
                return invalid_template("URI template contains invalid RFC 6570 variable name");
            }
            for (const auto& existing : variable_names) {
                if (existing == varspec) {
                    return invalid_template("URI template contains duplicate variable name");
                }
            }
            if (variable_names.size() >= max_uri_template_variables) {
                return invalid_template("URI template exceeds maximum variable count");
            }
            const std::size_t idx = variable_names.size();
            variable_names.emplace_back(varspec);
            tok.var_indices.push_back(idx);

            if (comma == std::string_view::npos) {
                break;
            }
            vpos = comma + 1;
            if (vpos == varlist.size()) {
                return invalid_template("URI template expression has trailing comma");
            }
        }

        tokens.push_back(std::move(tok));
        pos = close + 1;
    }

    // Determine effective value character classes with right-to-left structural context.
    bool seen_fragment = false;
    bool seen_query = false;
    for (std::size_t i = tokens.size(); i-- > 0;) {
        auto& tok = tokens[i];
        if (!tok.is_expr) {
            if (tok.literal.find('#') != std::string::npos) {
                seen_fragment = true;
            }
            if (tok.literal.find('?') != std::string::npos) {
                seen_query = true;
            }
            continue;
        }
        if (tok.op == template_op::reserved) {
            ascii_set allowed = k_reserved_set;
            if (tok.var_indices.size() > 1) {
                allowed.clear(',');
            }
            if (seen_fragment || seen_query) {
                allowed.clear('#');
            }
            if (seen_query) {
                allowed.clear('?');
            }
            tok.allowed = allowed;
        } else if (tok.op == template_op::fragment) {
            ascii_set allowed = k_fragment_set;
            if (tok.var_indices.size() > 1) {
                allowed.clear(',');
            }
            tok.allowed = allowed;
            seen_fragment = true;
        } else if (tok.op == template_op::label) {
            ascii_set allowed = k_unreserved_set;
            if (tok.var_indices.size() > 1) {
                allowed.clear('.');
            }
            tok.allowed = allowed;
        } else {
            tok.allowed = k_unreserved_set;
            if (tok.op == template_op::query) {
                seen_query = true;
            }
        }
    }

    // Reject ambiguous adjacent expressions (no separating literal).
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        if (!tokens[i].is_expr || !tokens[i + 1].is_expr) {
            continue;
        }
        const op_spec next_spec = spec_for(tokens[i + 1].op);
        if (next_spec.first == '\0') {
            return invalid_template("URI template has ambiguous adjacent expressions without delimiter");
        }
        if (tokens[i].allowed.contains(next_spec.first)) {
            return invalid_template("URI template adjacent expression prefix is ambiguous with preceding value");
        }
    }

    // Validate dummy RFC 6570 expansion (substituting "a" for every variable) against RFC 3986.
    std::string dummy;
    dummy.reserve(tmpl.size() + variable_names.size() * 4);
    for (const auto& tok : tokens) {
        if (!tok.is_expr) {
            dummy.append(tok.literal);
            continue;
        }
        const op_spec spec = spec_for(tok.op);
        for (std::size_t j = 0; j < tok.var_indices.size(); ++j) {
            const char delim = (j == 0) ? spec.first : spec.sep;
            if (delim != '\0') {
                dummy.push_back(delim);
            }
            if (spec.named) {
                dummy.append(variable_names[tok.var_indices[j]]);
                dummy.push_back('=');
            }
            dummy.push_back('a');
        }
    }
    if (!valid_resource_uri(dummy)) {
        return invalid_template("URI template dummy expansion is not a valid RFC 3986 URI");
    }

    // Lower validated tokens into flat O(N*M) match steps.
    compiled_uri_template compiled;
    compiled.raw_ = std::string(tmpl);
    compiled.variable_names_ = std::move(variable_names);

    std::size_t next_layer = 0;
    compiled.steps_.reserve(tokens.size() + compiled.variable_names_.size());
    for (auto& tok : tokens) {
        if (!tok.is_expr) {
            match_step step;
            step.kind = step_kind::literal;
            step.literal_text = std::move(tok.literal);
            if (step.literal_text.size() >= 2) {
                step.kmp_pi = build_kmp_pi(step.literal_text);
            }
            compiled.steps_.push_back(std::move(step));
            continue;
        }

        const op_spec spec = spec_for(tok.op);
        if (!spec.named) {
            for (std::size_t j = 0; j < tok.var_indices.size(); ++j) {
                match_step step;
                step.kind = step_kind::unnamed_var;
                step.prefix = (j == 0) ? spec.first : spec.sep;
                step.allowed = tok.allowed;
                step.var_index = tok.var_indices[j];
                step.layer_offset = next_layer++;
                compiled.steps_.push_back(std::move(step));
            }
        } else {
            match_step step;
            step.kind = step_kind::named_group;
            step.prefix = spec.first;
            step.sep = spec.sep;
            step.allow_bare_empty = spec.allow_bare_empty;
            step.layer_offset = next_layer;
            next_layer += tok.var_indices.size();
            step.group_var_indices = std::move(tok.var_indices);
            compiled.steps_.push_back(std::move(step));
        }
    }

    return compiled;
}

} // namespace synapse::detail

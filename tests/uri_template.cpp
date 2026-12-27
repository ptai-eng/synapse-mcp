#include <synapse/detail/uri.hpp>
#include <synapse/detail/uri_template.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

using synapse::detail::compile_uri_template;
using synapse::detail::max_uri_template_bytes;
using synapse::detail::max_uri_template_expressions;
using synapse::detail::max_uri_template_match_bytes;
using synapse::detail::max_uri_template_variables;
using synapse::detail::valid_resource_uri;

bool oracle_is_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool oracle_is_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

bool oracle_is_hex(char ch) noexcept {
    return oracle_is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

bool oracle_is_unreserved(char ch) noexcept {
    return oracle_is_alpha(ch) || oracle_is_digit(ch) ||
           ch == '-' || ch == '.' || ch == '_' || ch == '~';
}

bool oracle_is_reserved(char ch) noexcept {
    return std::string_view(":/?#[]@!$&'()*+,;=").find(ch) != std::string_view::npos;
}

void append_pct(std::string& out, unsigned char byte) {
    static constexpr char k_hex[] = "0123456789ABCDEF";
    out.push_back('%');
    out.push_back(k_hex[(byte >> 4u) & 0x0Fu]);
    out.push_back(k_hex[byte & 0x0Fu]);
}

std::string oracle_encode(std::string_view value, bool allow_reserved) {
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (oracle_is_unreserved(ch)) {
            out.push_back(ch);
        } else if (allow_reserved && oracle_is_reserved(ch)) {
            out.push_back(ch);
        } else if (allow_reserved && ch == '%' && value.size() - i >= 3 &&
                   oracle_is_hex(value[i + 1]) && oracle_is_hex(value[i + 2])) {
            out.append(value.substr(i, 3));
            i += 2;
        } else {
            append_pct(out, static_cast<unsigned char>(ch));
        }
    }
    return out;
}

// Independent RFC 6570 Level 1-3 scalar expansion oracle.
std::string expand_oracle(std::string_view tmpl, const std::map<std::string, std::string>& vars) {
    std::string out;
    out.reserve(tmpl.size() * 2);

    std::size_t pos = 0;
    while (pos < tmpl.size()) {
        const std::size_t open = tmpl.find('{', pos);
        if (open == std::string_view::npos) {
            out.append(tmpl.substr(pos));
            break;
        }
        out.append(tmpl.substr(pos, open - pos));
        const std::size_t close = tmpl.find('}', open + 1);
        REQUIRE(close != std::string_view::npos);
        std::string_view body = tmpl.substr(open + 1, close - (open + 1));

        char first = '\0';
        char sep = ',';
        bool named = false;
        bool ifemp_eq = false;
        bool allow_reserved = false;

        if (!body.empty()) {
            const char lead = body.front();
            if (lead == '+') {
                allow_reserved = true;
                body.remove_prefix(1);
            } else if (lead == '#') {
                first = '#';
                allow_reserved = true;
                body.remove_prefix(1);
            } else if (lead == '.') {
                first = '.';
                sep = '.';
                body.remove_prefix(1);
            } else if (lead == '/') {
                first = '/';
                sep = '/';
                body.remove_prefix(1);
            } else if (lead == ';') {
                first = ';';
                sep = ';';
                named = true;
                body.remove_prefix(1);
            } else if (lead == '?') {
                first = '?';
                sep = '&';
                named = true;
                ifemp_eq = true;
                body.remove_prefix(1);
            } else if (lead == '&') {
                first = '&';
                sep = '&';
                named = true;
                ifemp_eq = true;
                body.remove_prefix(1);
            }
        }

        bool emitted_any = false;
        std::size_t vpos = 0;
        while (vpos <= body.size()) {
            const std::size_t comma = body.find(',', vpos);
            const std::string_view vname =
                comma == std::string_view::npos
                    ? body.substr(vpos)
                    : body.substr(vpos, comma - vpos);
            const auto it = vars.find(std::string(vname));
            if (it != vars.end()) {
                const char delim = emitted_any ? sep : first;
                if (delim != '\0') {
                    out.push_back(delim);
                }
                emitted_any = true;
                if (named) {
                    out.append(vname);
                    if (it->second.empty()) {
                        if (ifemp_eq) {
                            out.push_back('=');
                        }
                    } else {
                        out.push_back('=');
                        out.append(oracle_encode(it->second, allow_reserved));
                    }
                } else {
                    out.append(oracle_encode(it->second, allow_reserved));
                }
            }
            if (comma == std::string_view::npos) {
                break;
            }
            vpos = comma + 1;
        }

        pos = close + 1;
    }

    return out;
}

std::string random_value(std::mt19937_64& rng, bool allow_empty, bool allow_dot,
                         bool allow_slash_reserved, bool allow_comma, bool allow_qmark,
                         bool allow_utf8) {
    static const std::vector<std::string_view> k_utf8_tokens = {
        "caf\xC3\xA9",
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",
        "\xF0\x9F\x9A\x80",
        "na\xC3\xAFve",
        "\xCE\xB1\xCE\xB2"
    };
    static constexpr std::string_view k_unreserved_nodot =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_~";
    static constexpr std::string_view k_special_encoded = " !@$()*+;=:/";
    static constexpr std::string_view k_reserved_safe = "/:@!$&'()*+;=";

    if (allow_empty && (rng() % 5u) == 0u) {
        return {};
    }

    const std::size_t len = 1u + static_cast<std::size_t>(rng() % 10u);
    std::string out;
    out.reserve(len * 3);
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint64_t pick = rng() % 10u;
        if (allow_utf8 && pick == 0u) {
            out.append(k_utf8_tokens[rng() % k_utf8_tokens.size()]);
        } else if (pick == 1u && allow_dot) {
            out.push_back('.');
        } else if (pick == 2u && allow_slash_reserved) {
            out.push_back(k_reserved_safe[rng() % k_reserved_safe.size()]);
        } else if (pick == 3u && allow_slash_reserved && allow_comma) {
            out.push_back(',');
        } else if (pick == 4u && allow_slash_reserved && allow_qmark) {
            out.push_back('?');
        } else if (pick == 5u && !allow_slash_reserved) {
            // Encoded as %HH for U-only operators (tests percent-encoding round-trip, incl. / and space).
            out.push_back(k_special_encoded[rng() % k_special_encoded.size()]);
        } else if (pick == 6u && !allow_slash_reserved) {
            // Literal '%' tests %25 round-trip for U-only operators.
            out.push_back('%');
        } else {
            out.push_back(k_unreserved_nodot[rng() % k_unreserved_nodot.size()]);
        }
    }
    return out;
}

} // namespace

TEST_CASE("uri_template.all_operators_unit", "[v050][uri_template]") {
    SECTION("static template with zero expressions") {
        auto compiled = compile_uri_template("app://status/health");
        REQUIRE(compiled.has_value());
        CHECK(compiled->raw() == "app://status/health");
        CHECK(compiled->variable_names().empty());
        CHECK_FALSE(compiled->has_variable("id"));

        auto m = compiled->match("app://status/health");
        REQUIRE(m.has_value());
        CHECK(m->empty());
        CHECK_FALSE(compiled->match("app://status/other").has_value());
    }

    SECTION("default-constructed template fails closed") {
        synapse::detail::compiled_uri_template empty;
        CHECK(empty.raw().empty());
        CHECK(empty.variable_names().empty());
        CHECK_FALSE(empty.has_variable("a"));
        CHECK_FALSE(empty.match("app://anything").has_value());
    }

    SECTION("simple {var} and {a,b}") {
        auto single = compile_uri_template("app://items/{id}");
        REQUIRE(single.has_value());
        CHECK(single->variable_names() == std::vector<std::string>{"id"});
        CHECK(single->has_variable("id"));
        CHECK_FALSE(single->has_variable("other"));

        auto m = single->match("app://items/item-42_v1.0~x");
        REQUIRE(m.has_value());
        CHECK((*m)["id"] == "item-42_v1.0~x");
        CHECK_FALSE(single->match("app://items/").has_value());
        CHECK_FALSE(single->match("app://items/a/b").has_value());

        auto multi = compile_uri_template("app://coords/{lat,lon}");
        REQUIRE(multi.has_value());
        auto mm = multi->match("app://coords/37.77,-122.42");
        REQUIRE(mm.has_value());
        CHECK((*mm)["lat"] == "37.77");
        CHECK((*mm)["lon"] == "-122.42");
        CHECK_FALSE(multi->match("app://coords/37.77").has_value());
        CHECK_FALSE(multi->match("app://coords/1,2,3").has_value());
    }

    SECTION("reserved {+var} and {+a,b} with query and fragment context") {
        auto single = compile_uri_template("file:///{+path}");
        REQUIRE(single.has_value());
        auto m = single->match("file:///dir/sub/file%20name.txt");
        REQUIRE(m.has_value());
        CHECK((*m)["path"] == "dir/sub/file name.txt");

        auto multi = compile_uri_template("app://files/{+a,b}");
        REQUIRE(multi.has_value());
        auto mm = multi->match("app://files/dir/one,dir/two");
        REQUIRE(mm.has_value());
        CHECK((*mm)["a"] == "dir/one");
        CHECK((*mm)["b"] == "dir/two");

        auto with_qf = compile_uri_template("app://repo/{+path}{?ref}{#line}");
        REQUIRE(with_qf.has_value());
        auto mqf = with_qf->match("app://repo/src/a/b.cpp?ref=main#L42");
        REQUIRE(mqf.has_value());
        CHECK((*mqf)["path"] == "src/a/b.cpp");
        CHECK((*mqf)["ref"] == "main");
        CHECK((*mqf)["line"] == "L42");

        auto mf_only = with_qf->match("app://repo/src/a/b.cpp#L10");
        REQUIRE(mf_only.has_value());
        CHECK((*mf_only)["path"] == "src/a/b.cpp");
        CHECK_FALSE(mf_only->contains("ref"));
        CHECK((*mf_only)["line"] == "L10");
    }

    SECTION("fragment {#var} and {#a,b}") {
        auto single = compile_uri_template("app://doc/guide{#section}");
        REQUIRE(single.has_value());
        auto m = single->match("app://doc/guide#ch1/sec-2?v=1");
        REQUIRE(m.has_value());
        CHECK((*m)["section"] == "ch1/sec-2?v=1");
        CHECK_FALSE(single->match("app://doc/guide").has_value());
        CHECK_FALSE(single->match("app://doc/guide#").has_value());

        auto multi = compile_uri_template("app://doc{#a,b}");
        REQUIRE(multi.has_value());
        auto mm = multi->match("app://doc#top/1,bottom/2");
        REQUIRE(mm.has_value());
        CHECK((*mm)["a"] == "top/1");
        CHECK((*mm)["b"] == "bottom/2");
    }

    SECTION("label {.var} and {.a,b}") {
        auto single = compile_uri_template("app://api{.ver}/status");
        REQUIRE(single.has_value());
        auto m = single->match("app://api.v1.2/status");
        REQUIRE(m.has_value());
        CHECK((*m)["ver"] == "v1.2");

        auto multi = compile_uri_template("app://host{.sub,tld}");
        REQUIRE(multi.has_value());
        auto mm = multi->match("app://host.api.dev");
        REQUIRE(mm.has_value());
        CHECK((*mm)["sub"] == "api");
        CHECK((*mm)["tld"] == "dev");
        CHECK_FALSE(multi->match("app://host.api").has_value());
        CHECK_FALSE(multi->match("app://host.a.b.c").has_value());
    }

    SECTION("path segment {/var} and {/a,b} with adjacent operators") {
        auto multi = compile_uri_template("app://store{/cat,id}{;fmt}{?lang}{#sec}");
        REQUIRE(multi.has_value());

        auto full = multi->match("app://store/books/99;fmt=json?lang=en#intro");
        REQUIRE(full.has_value());
        CHECK((*full)["cat"] == "books");
        CHECK((*full)["id"] == "99");
        CHECK((*full)["fmt"] == "json");
        CHECK((*full)["lang"] == "en");
        CHECK((*full)["sec"] == "intro");

        auto minimal = multi->match("app://store/books/99#intro");
        REQUIRE(minimal.has_value());
        CHECK((*minimal)["cat"] == "books");
        CHECK((*minimal)["id"] == "99");
        CHECK_FALSE(minimal->contains("fmt"));
        CHECK_FALSE(minimal->contains("lang"));
        CHECK((*minimal)["sec"] == "intro");
    }

    SECTION("path-style parameter {;var} and {;a,b}") {
        auto param = compile_uri_template("app://matrix{;x,y,empty}");
        REQUIRE(param.has_value());

        auto all = param->match("app://matrix;x=1024;y=768;empty");
        REQUIRE(all.has_value());
        CHECK(*all == (std::map<std::string, std::string>{{"x", "1024"}, {"y", "768"}, {"empty", ""}}));

        auto partial = param->match("app://matrix;x=10;empty");
        REQUIRE(partial.has_value());
        CHECK(*partial == (std::map<std::string, std::string>{{"x", "10"}, {"empty", ""}}));

        auto none = param->match("app://matrix");
        REQUIRE(none.has_value());
        CHECK(none->empty());

        CHECK_FALSE(param->match("app://matrix;y=1;x=2").has_value());
        CHECK_FALSE(param->match("app://matrix;unknown=1").has_value());
    }

    SECTION("form-style query {?a,b} and continuation {&c,d}") {
        auto q = compile_uri_template("app://search{?q,page}{&limit,sort}");
        REQUIRE(q.has_value());

        auto full = q->match("app://search?q=hello%20world&page=2&limit=50&sort=asc");
        REQUIRE(full.has_value());
        CHECK(*full == (std::map<std::string, std::string>{
                           {"q", "hello world"}, {"page", "2"}, {"limit", "50"}, {"sort", "asc"}}));

        auto empty_val = q->match("app://search?q=&limit=");
        REQUIRE(empty_val.has_value());
        CHECK(*empty_val == (std::map<std::string, std::string>{{"q", ""}, {"limit", ""}}));

        auto omitted = q->match("app://search");
        REQUIRE(omitted.has_value());
        CHECK(omitted->empty());

        CHECK_FALSE(q->match("app://search?q").has_value());
        CHECK_FALSE(q->match("app://search?page=1&q=2").has_value());
        CHECK_FALSE(q->match("app://search?q=1&q=2").has_value());

        auto cont = compile_uri_template("app://feed?fixed=1{&cursor,limit}");
        REQUIRE(cont.has_value());
        auto cm1 = cont->match("app://feed?fixed=1&limit=25");
        REQUIRE(cm1.has_value());
        CHECK(*cm1 == (std::map<std::string, std::string>{{"limit", "25"}}));
        auto cm2 = cont->match("app://feed?fixed=1");
        REQUIRE(cm2.has_value());
        CHECK(cm2->empty());
    }

    SECTION("UTF-8 multibyte and percent-encoded slash %2F") {
        auto tpl = compile_uri_template("app://docs{/dir,name}{?tag}");
        REQUIRE(tpl.has_value());
        auto m = tpl->match("app://docs/a%2Fb/caf%C3%A9-%E6%97%A5%E6%9C%AC%E8%AA%9E?tag=%F0%9F%9A%80%25100");
        REQUIRE(m.has_value());
        CHECK((*m)["dir"] == "a/b");
        CHECK((*m)["name"] == "caf\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
        CHECK((*m)["tag"] == "\xF0\x9F\x9A\x80%100");
    }

    SECTION("invalid URIs and overlong URIs rejected by match") {
        auto tpl = compile_uri_template("app://items/{id}");
        REQUIRE(tpl.has_value());
        CHECK_FALSE(tpl->match("app://items/bad space").has_value());
        CHECK_FALSE(tpl->match("app://items/bad%2").has_value());
        CHECK_FALSE(tpl->match("app://items/bad%ZZ").has_value());
        CHECK_FALSE(tpl->match("app://items/bad\nline").has_value());
        CHECK_FALSE(tpl->match("app://items/bad\x80").has_value());

        std::string exact_max = "app://items/";
        exact_max.append(max_uri_template_match_bytes - exact_max.size(), 'a');
        REQUIRE(exact_max.size() == max_uri_template_match_bytes);
        auto m_ok = tpl->match(exact_max);
        REQUIRE(m_ok.has_value());
        CHECK((*m_ok)["id"].size() == max_uri_template_match_bytes - 12);

        std::string over_max = exact_max;
        over_max.push_back('a');
        CHECK_FALSE(tpl->match(over_max).has_value());
    }
}

TEST_CASE("uri_template.compile_rejections", "[v050][uri_template]") {
    const std::vector<std::string> bad_templates = {
        // Empty and non-printable / non-ASCII
        "",
        "app://host/{a} ",
        "app://host/\t{a}",
        "app://host/\n{a}",
        "app://host/caf\xC3\xA9/{a}",
        // Missing or dynamic scheme
        "/{id}",
        "//host/{id}",
        "{scheme}://host/{id}",
        "http{s}://host/{id}",
        "1app://host/{id}",
        "://host/{id}",
        // Malformed braces
        "app://host/{id",
        "app://host/id}",
        "app://host/{}",
        "app://host/{{id}}",
        "app://host/{a{b}}",
        "app://host/{+}",
        "app://host/{/}",
        "app://host/{a,}",
        "app://host/{,a}",
        "app://host/{a,,b}",
        // Unsupported / reserved operators
        "app://host/{=a}",
        "app://host/{,a}",
        "app://host/{!a}",
        "app://host/{@a}",
        "app://host/{|a}",
        "app://host/{$a}",
        // Level 4 modifiers
        "app://host/{var*}",
        "app://host/{var:3}",
        "app://host/{+path*}",
        "app://host{/a,b:2}",
        "app://host{?q*}",
        // Invalid RFC 6570 varnames
        "app://host/{a-b}",
        "app://host/{a..b}",
        "app://host/{a.}",
        "app://host/{/a.}",
        "app://host/{/.a}",
        "app://host/{a%2}",
        "app://host/{a%ZZ}",
        // Duplicate variable names
        "app://host/{a,a}",
        "app://host/{a}/{a}",
        "app://host/{a}{?a}",
        // Ambiguous adjacent expressions
        "app://host/{a}{b}",
        "app://host/{+a}{b}",
        "app://host/{a}{+b}",
        "app://host{/a}{b}",
        "app://host{.a}{b}",
        "app://host/{+a}{.b}",
        "app://host/{+a}{/b}",
        "app://host/{+a}{;b}",
        "app://host/{+a}{&b}",
        "app://host{.a}{.b}",
        "app://host/{a}{.b}",
        "app://host{#a}{?b}",
        // Invalid literal / dummy RFC 3986 URI failures
        "app://host/{a}\\bad",
        "app://host/{a}%2{b}",
        "app://host/{a}%ZZ",
        "app://host#frag{#b}",
        "app://host{#a}#frag",
        "app://[invalid]/{a}",
        "app://host:{port}/path",
    };

    for (const auto& tmpl : bad_templates) {
        INFO("template: " << tmpl);
        const auto res = compile_uri_template(tmpl);
        CHECK_FALSE(res.has_value());
        if (!res.has_value()) {
            CHECK(res.error().code == synapse::sdk_errc::invalid_schema);
            CHECK_FALSE(res.error().message.empty());
        }
    }

    SECTION("exact boundary limits") {
        // Length bound: 4096 accepted, 4097 rejected.
        std::string max_len = "app://h/";
        max_len.append(max_uri_template_bytes - max_len.size() - 3, 'a');
        max_len.append("{x}");
        REQUIRE(max_len.size() == max_uri_template_bytes);
        CHECK(compile_uri_template(max_len).has_value());

        std::string over_len = "app://h/";
        over_len.append(max_uri_template_bytes - over_len.size() - 2, 'a');
        over_len.append("{x}");
        REQUIRE(over_len.size() == max_uri_template_bytes + 1);
        CHECK_FALSE(compile_uri_template(over_len).has_value());

        // Expression count bound: 32 accepted, 33 rejected.
        std::string expr32 = "app://h";
        for (std::size_t i = 0; i < max_uri_template_expressions; ++i) {
            expr32.append("{/v");
            expr32.append(std::to_string(i));
            expr32.push_back('}');
        }
        CHECK(compile_uri_template(expr32).has_value());

        std::string expr33 = expr32;
        expr33.append("{/v32}");
        CHECK_FALSE(compile_uri_template(expr33).has_value());

        // Variable count bound inside one expression: 32 accepted, 33 rejected.
        std::string vars32 = "app://h{/";
        for (std::size_t i = 0; i < max_uri_template_variables; ++i) {
            if (i > 0) {
                vars32.push_back(',');
            }
            vars32.push_back('v');
            vars32.append(std::to_string(i));
        }
        vars32.push_back('}');
        CHECK(compile_uri_template(vars32).has_value());

        std::string vars33 = vars32;
        vars33.pop_back();
        vars33.append(",v32}");
        CHECK_FALSE(compile_uri_template(vars33).has_value());
    }
}

TEST_CASE("uri_template.differential_oracle_600_cases", "[v050][uri_template][oracle]") {
    std::mt19937_64 rng(0x5EED6570CAFEBABEULL);

    struct var_spec {
        std::string name;
        bool optional = false;
        bool allow_empty = false;
        bool allow_dot = true;
        bool allow_reserved = false;
        bool allow_comma = false;
        bool allow_qmark = false;
    };

    constexpr std::size_t k_total_cases = 600;
    for (std::size_t tc = 0; tc < k_total_cases; ++tc) {
        std::string tmpl;
        std::vector<var_spec> specs;
        const std::size_t family = tc % 10u;

        if (family == 0u) {
            // Simple single + multi-var
            tmpl = "app://svc/{a}/sub/{b,c}";
            specs = {
                {"a", false, false, true, false, false, false},
                {"b", false, false, true, false, false, false},
                {"c", false, false, true, false, false, false},
            };
        } else if (family == 1u) {
            // Reserved single + query + fragment
            tmpl = "file:///{+path}{?rev,fmt}{#frag}";
            specs = {
                {"path", false, false, true, true, true, false},
                {"rev", true, true, true, false, false, false},
                {"fmt", true, true, true, false, false, false},
                {"frag", false, false, true, true, true, true},
            };
        } else if (family == 2u) {
            // Reserved multi-var + fragment multi-var
            tmpl = "app://res/{+a,b}{#c,d}";
            specs = {
                {"a", false, false, true, true, false, true},
                {"b", false, false, true, true, false, true},
                {"c", false, false, true, true, false, true},
                {"d", false, false, true, true, false, true},
            };
        } else if (family == 3u) {
            // Single-var label (dot allowed inside value) + path
            tmpl = "app://node{.host}{/dir,file}";
            specs = {
                {"host", false, false, true, false, false, false},
                {"dir", false, false, true, false, false, false},
                {"file", false, false, true, false, false, false},
            };
        } else if (family == 4u) {
            // Multi-var label (dot excluded inside each label value) + param
            tmpl = "app://dns{.sub,dom,tld}{;ttl,cls}";
            specs = {
                {"sub", false, false, false, false, false, false},
                {"dom", false, false, false, false, false, false},
                {"tld", false, false, false, false, false, false},
                {"ttl", true, true, true, false, false, false},
                {"cls", true, true, true, false, false, false},
            };
        } else if (family == 5u) {
            // Path-style params + query + query continuation
            tmpl = "app://api{/ver}{;env,region,debug}{?q,page}{&limit,sort}";
            specs = {
                {"ver", false, false, true, false, false, false},
                {"env", true, true, true, false, false, false},
                {"region", true, true, true, false, false, false},
                {"debug", true, true, true, false, false, false},
                {"q", true, true, true, false, false, false},
                {"page", true, true, true, false, false, false},
                {"limit", true, true, true, false, false, false},
                {"sort", true, true, true, false, false, false},
            };
        } else if (family == 6u) {
            // Query continuation after fixed literal query
            tmpl = "app://feed/{ns}?v=1{&cursor,tag,after}{#anchor}";
            specs = {
                {"ns", false, false, true, false, false, false},
                {"cursor", true, true, true, false, false, false},
                {"tag", true, true, true, false, false, false},
                {"after", true, true, true, false, false, false},
                {"anchor", false, false, true, true, true, true},
            };
        } else if (family == 7u) {
            // URN scheme with simple vars + percent-encoded varname
            tmpl = "urn:example:{ns}:{item_id}{?opt_a.1,opt%20b}";
            specs = {
                {"ns", false, false, true, false, false, false},
                {"item_id", false, false, true, false, false, false},
                {"opt_a.1", true, true, true, false, false, false},
                {"opt%20b", true, true, true, false, false, false},
            };
        } else if (family == 8u) {
            // Adjacent path segments + fragment
            tmpl = "app://tree{/a}{/b,c}{/d}{#f}";
            specs = {
                {"a", false, false, true, false, false, false},
                {"b", false, false, true, false, false, false},
                {"c", false, false, true, false, false, false},
                {"d", false, false, true, false, false, false},
                {"f", false, false, true, true, true, true},
            };
        } else {
            // Full kitchen-sink pipeline across all 8 operators
            tmpl = "custom+v1://srv{.env}/p/{id}{/s1,s2}{;m1,m2}?base=0{&c1,c2}{#h1}";
            specs = {
                {"env", false, false, true, false, false, false},
                {"id", false, false, true, false, false, false},
                {"s1", false, false, true, false, false, false},
                {"s2", false, false, true, false, false, false},
                {"m1", true, true, true, false, false, false},
                {"m2", true, true, true, false, false, false},
                {"c1", true, true, true, false, false, false},
                {"c2", true, true, true, false, false, false},
                {"h1", false, false, true, true, true, true},
            };
        }

        const auto compiled = compile_uri_template(tmpl);
        REQUIRE(compiled.has_value());

        std::map<std::string, std::string> vars;
        for (const auto& sp : specs) {
            if (sp.optional && (rng() % 3u) == 0u) {
                continue;
            }
            vars.emplace(sp.name,
                         random_value(rng, sp.allow_empty, sp.allow_dot,
                                      sp.allow_reserved, sp.allow_comma, sp.allow_qmark, true));
        }

        const std::string expanded = expand_oracle(tmpl, vars);
        INFO("case=" << tc << " tmpl=" << tmpl << " expanded=" << expanded);
        REQUIRE(valid_resource_uri(expanded));
        REQUIRE(expanded.size() <= max_uri_template_match_bytes);

        const auto matched = compiled->match(expanded);
        REQUIRE(matched.has_value());
        CHECK(*matched == vars);
    }
}

TEST_CASE("uri_template.anti_redos_8192_under_5ms", "[v050][uri_template][perf]") {
    struct redos_case {
        std::string name;
        std::string tmpl;
        std::string uri;
    };

    std::vector<redos_case> cases;

    // 1. Multi-segment reserved path with repeated literal separator and failing tail.
    {
        std::string uri = "app://h/";
        while (uri.size() + 2 <= max_uri_template_match_bytes - 5) {
            uri.append("a/");
        }
        uri.append("fail");
        cases.push_back({"reserved_multi_slash", "app://h/{+a}/{+b}/{+c}/{+d}/tail", std::move(uri)});
    }

    // 2. Repeated path segments against multi-var {/a,b,c,d,e,f} with failing suffix.
    {
        std::string uri = "app://h";
        while (uri.size() + 2 <= max_uri_template_match_bytes - 5) {
            uri.append("/a");
        }
        uri.append("/miss");
        cases.push_back({"path_multi_var", "app://h{/a,b,c,d,e,f}/end", std::move(uri)});
    }

    // 3. Repeated dot labels against {.a,b,c,d} with failing suffix.
    {
        std::string uri = "app://h";
        while (uri.size() + 2 <= max_uri_template_match_bytes - 5) {
            uri.append(".x");
        }
        uri.append(".miss");
        cases.push_back({"label_dots", "app://h{.a,b,c,d}.end", std::move(uri)});
    }

    // 4. Repeated query continuations against {?a,b,c,d,e,f,g,h} with failing tail.
    {
        std::string uri = "app://h?a=1";
        while (uri.size() + 4 <= max_uri_template_match_bytes - 6) {
            uri.append("&b=1");
        }
        uri.append("&z=bad");
        cases.push_back({"query_repeated", "app://h{?a,b,c,d,e,f,g,h}", std::move(uri)});
    }

    // 5. Max 32 variables with alternating reserved expressions and periodic literals.
    {
        std::string tmpl = "app://h";
        for (std::size_t i = 0; i < 16; ++i) {
            tmpl.append("/x/{+v");
            tmpl.append(std::to_string(i));
            tmpl.push_back('}');
        }
        tmpl.append("/tail");

        std::string uri = "app://h";
        while (uri.size() + 4 <= max_uri_template_match_bytes - 5) {
            uri.append("/x/y");
        }
        uri.append("/nope");
        cases.push_back({"periodic_16_reserved", std::move(tmpl), std::move(uri)});
    }

    // Strict < 5 ms wall-clock budget on uninstrumented Debug and Release builds.
    // Sanitizer instrumentation (TSan/ASan) adds ~7-10x per-access shadow overhead
    // on the O(N*M) DP table, and MSVC Debug (/Od + iterator debugging) adds similar
    // constant-factor overhead on shared CI runners; relax only the constant budget
    // there while still failing immediately on any super-linear/backtracking blowup.
#if defined(__has_feature)
#  if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#    define SYNAPSE_URI_TEMPLATE_INSTRUMENTED 1
#  endif
#endif
#if (defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)) && \
    !defined(SYNAPSE_URI_TEMPLATE_INSTRUMENTED)
#  define SYNAPSE_URI_TEMPLATE_INSTRUMENTED 1
#endif
#if defined(SYNAPSE_URI_TEMPLATE_INSTRUMENTED)
    constexpr long long budget_us = 100'000;
#elif defined(_MSC_VER) && !defined(NDEBUG)
    constexpr long long budget_us = 50'000;
#else
    constexpr long long budget_us = 5'000;
#endif
#undef SYNAPSE_URI_TEMPLATE_INSTRUMENTED

    for (const auto& tc : cases) {
        const auto compiled = compile_uri_template(tc.tmpl);
        REQUIRE(compiled.has_value());
        REQUIRE(tc.uri.size() <= max_uri_template_match_bytes);
        REQUIRE(valid_resource_uri(tc.uri));

        const auto start = std::chrono::steady_clock::now();
        const auto res = compiled->match(tc.uri);
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();

        INFO("case=" << tc.name << " uri_bytes=" << tc.uri.size()
             << " elapsed_us=" << elapsed_us << " budget_us=" << budget_us);
        CHECK_FALSE(res.has_value());
        CHECK(elapsed_us < budget_us);
    }
}

#include <catch2/catch_test_macros.hpp>

#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/utf8.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

// Verbatim legacy oracle from v0.6.0 server_policy.hpp:88-93.
bool legacy_valid_text(std::string_view text) {
    for (const unsigned char ch : text) {
        if ((ch < 32 && ch != '\t' && ch != '\n' && ch != '\r') || ch == 127) return false;
    }
    try {
        (void)nlohmann::json(text).dump();
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

// Independent RFC 3629 oracle backed by nlohmann::json::dump() (allows C0/DEL).
bool legacy_valid_utf8(std::string_view text) {
    try {
        (void)nlohmann::json(text).dump();
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

} // namespace

TEST_CASE("v070.oracle.utf8.exhaustive_1byte_and_2byte", "[v070][oracle][utf8]") {
    std::string buf;
    buf.resize(1);
    for (int b0 = 0; b0 < 256; ++b0) {
        buf[0] = static_cast<char>(b0);
        INFO("1-byte b0=" << b0);
        CHECK(synapse::detail::valid_utf8(buf) == legacy_valid_utf8(buf));
        CHECK(synapse::detail::valid_text_utf8(buf) == legacy_valid_text(buf));
        CHECK(synapse::detail::server_policy::valid_text(buf) == legacy_valid_text(buf));
    }

    // Explicitly verify embedded NUL & control byte divergence between the two validators.
    const std::string_view nul("\0", 1);
    CHECK(synapse::detail::valid_utf8(nul));
    CHECK_FALSE(synapse::detail::valid_text_utf8(nul));
    CHECK(synapse::detail::valid_utf8("\x01\x1f\x7f"));
    CHECK_FALSE(synapse::detail::valid_text_utf8("\x01"));
    CHECK_FALSE(synapse::detail::valid_text_utf8("\x7f"));
    CHECK(synapse::detail::valid_text_utf8("\t\n\r"));

    buf.resize(2);
    for (int b0 = 0; b0 < 256; ++b0) {
        buf[0] = static_cast<char>(b0);
        for (int b1 = 0; b1 < 256; ++b1) {
            buf[1] = static_cast<char>(b1);
            if (synapse::detail::valid_utf8(buf) != legacy_valid_utf8(buf) ||
                synapse::detail::valid_text_utf8(buf) != legacy_valid_text(buf)) {
                FAIL("2-byte mismatch at b0=" << b0 << " b1=" << b1);
            }
        }
    }
}

TEST_CASE("v070.oracle.utf8.three_and_four_byte_boundaries", "[v070][oracle][utf8]") {
    const std::vector<std::string> cases = {
        "",
        "hello world",
        std::string("a\0b", 3),
        "tab\tnewline\ncr\r",
        // 2-byte boundaries (overlong C0/C1, valid C2 80 .. DF BF)
        "\xC0\xAF", "\xC1\xBF", "\xC2\x7F", "\xC2\x80", "\xDF\xBF", "\xDF\xC0", "\xC2",
        // 3-byte boundaries (overlong E0 80..9F, valid E0 A0 80, surrogates ED A0 80..ED BF BF, max BMP EF BF BF)
        "\xE0\x80\x80", "\xE0\x9F\xBF", "\xE0\xA0\x80", "\xE0\xBF\xBF",
        "\xE1\x80\x80", "\xEC\xBF\xBF",
        "\xED\x7F\xBF", "\xED\x80\x80", "\xED\x9F\xBF",
        "\xED\xA0\x80", "\xED\xAD\xBF", "\xED\xAE\x80", "\xED\xBF\xBF",
        "\xEE\x80\x80", "\xEF\xBF\xBE", "\xEF\xBF\xBF",
        "\xE2\x82", "\xE2", "\xE2\x82\xAC", // truncated & valid Euro sign
        // 4-byte boundaries (overlong F0 80..8F, valid U+10000, max U+10FFFF, >U+10FFFF F4 90.., F5..)
        "\xF0\x80\x80\x80", "\xF0\x8F\xBF\xBF", "\xF0\x90\x80\x80", "\xF0\xBF\xBF\xBF",
        "\xF1\x80\x80\x80", "\xF3\xBF\xBF\xBF",
        "\xF4\x7F\xBF\xBF", "\xF4\x80\x80\x80", "\xF4\x8F\xBF\xBF",
        "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xFF\xFF\xFF\xFF",
        "\xF0\x9F\x98", "\xF0\x9F", "\xF0",
        // Valid 4-byte emoji + embedded NUL + invalid tail
        std::string("\xF0\x9F\x98\x80\0ok", 7),
        std::string(1024, 'x') + "\xED\xA0\x80",
        std::string(1024, 'y') + "\x00",
    };

    for (const auto& s : cases) {
        CHECK(synapse::detail::valid_utf8(s) == legacy_valid_utf8(s));
        CHECK(synapse::detail::valid_text_utf8(s) == legacy_valid_text(s));
        CHECK(synapse::detail::server_policy::valid_text(s) == legacy_valid_text(s));
    }
}

TEST_CASE("v070.oracle.utf8.hundred_thousand_seeded_random_strings", "[v070][oracle][utf8]") {
    std::mt19937_64 rng(0x5EED'C0DE'0700ULL);
    std::uniform_int_distribution<std::size_t> len_dist(0, 32);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    std::uniform_int_distribution<int> mode_dist(0, 3);
    std::string s;

    for (int i = 0; i < 100'000; ++i) {
        const std::size_t len = len_dist(rng);
        s.clear();
        const int mode = mode_dist(rng);
        if (mode == 0) {
            // Pure random bytes.
            for (std::size_t j = 0; j < len; ++j) s.push_back(static_cast<char>(byte_dist(rng)));
        } else if (mode == 1) {
            // Biased toward multi-byte lead/continuation bytes and surrogates.
            static constexpr unsigned char k_interesting[] = {
                0x00, 0x09, 0x0A, 0x0D, 0x1F, 0x20, 0x7F, 0x80, 0x8F, 0x90,
                0x9F, 0xA0, 0xAD, 0xAE, 0xBF, 0xC0, 0xC1, 0xC2, 0xDF, 0xE0,
                0xED, 0xEE, 0xEF, 0xF0, 0xF4, 0xF5, 0xFF
            };
            std::uniform_int_distribution<std::size_t> idx(0, sizeof(k_interesting) - 1);
            for (std::size_t j = 0; j < len; ++j) s.push_back(static_cast<char>(k_interesting[idx(rng)]));
        } else {
            // Valid UTF-8 code points (including C0/DEL occasionally) with optional corruption.
            std::uniform_int_distribution<std::uint32_t> cp_dist(0, 0x10FFFF);
            while (s.size() < len) {
                const std::uint32_t cp = cp_dist(rng);
                if (cp >= 0xD800 && cp <= 0xDFFF) continue;
                if (cp < 0x80) {
                    s.push_back(static_cast<char>(cp));
                } else if (cp < 0x800) {
                    s.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    s.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    s.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                    s.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                    s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }
            if (mode == 3 && !s.empty()) {
                s[byte_dist(rng) % s.size()] = static_cast<char>(byte_dist(rng));
            }
        }
        if (synapse::detail::valid_utf8(s) != legacy_valid_utf8(s) ||
            synapse::detail::valid_text_utf8(s) != legacy_valid_text(s)) {
            FAIL("Random mismatch at iter=" << i);
        }
    }
}

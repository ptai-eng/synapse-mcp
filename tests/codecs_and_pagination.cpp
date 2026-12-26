#include <catch2/catch_test_macros.hpp>

#include <synapse/detail/base64.hpp>
#include <synapse/detail/mime.hpp>
#include <synapse/detail/pagination.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::vector<std::byte> bytes_from_string(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string string_from_bytes(std::span<const std::byte> data) {
    std::string out;
    out.reserve(data.size());
    for (const std::byte b : data) {
        out.push_back(static_cast<char>(std::to_integer<unsigned char>(b)));
    }
    return out;
}

std::string make_crafted_cursor(std::uint8_t m0,
                                std::uint8_t m1,
                                std::uint8_t version,
                                std::uint8_t method_tag,
                                std::uint64_t generation,
                                std::uint64_t offset) {
    std::array<std::byte, synapse::detail::cursor_raw_bytes> raw{};
    raw[0] = static_cast<std::byte>(m0);
    raw[1] = static_cast<std::byte>(m1);
    raw[2] = static_cast<std::byte>(version);
    raw[3] = static_cast<std::byte>(method_tag);
    synapse::detail::pagination_internal::write_be64(std::span<std::byte, 8>(raw.data() + 4, 8), generation);
    synapse::detail::pagination_internal::write_be64(std::span<std::byte, 8>(raw.data() + 12, 8), offset);
    const std::uint32_t crc = synapse::detail::crc32_ieee(std::span<const std::byte>(raw.data(), 20));
    synapse::detail::pagination_internal::write_be32(std::span<std::byte, 4>(raw.data() + 20, 4), crc);
    return synapse::detail::encode_base64url_nopad(raw);
}

} // namespace

TEST_CASE("v050.base64.rfc4648_vectors_and_roundtrip", "[v050][base64]") {
    struct vector_case {
        std::string_view plain;
        std::string_view standard_b64;
        std::string_view url_b64;
    };

    const std::array<vector_case, 7> vectors{{
        {"", "", ""},
        {"f", "Zg==", "Zg"},
        {"fo", "Zm8=", "Zm8"},
        {"foo", "Zm9v", "Zm9v"},
        {"foob", "Zm9vYg==", "Zm9vYg"},
        {"fooba", "Zm9vYmE=", "Zm9vYmE"},
        {"foobar", "Zm9vYmFy", "Zm9vYmFy"},
    }};

    for (const auto& tc : vectors) {
        const auto raw = bytes_from_string(tc.plain);
        CHECK(synapse::detail::encode_base64(raw) == tc.standard_b64);
        CHECK(synapse::detail::encode_base64url_nopad(raw) == tc.url_b64);

        const auto dec_std = synapse::detail::decode_base64(tc.standard_b64);
        REQUIRE(dec_std.has_value());
        CHECK(string_from_bytes(*dec_std) == tc.plain);

        const auto dec_pub = synapse::from_base64(tc.standard_b64);
        REQUIRE(dec_pub.has_value());
        CHECK(string_from_bytes(*dec_pub) == tc.plain);

        const auto dec_url = synapse::detail::decode_base64url_nopad(tc.url_b64);
        REQUIRE(dec_url.has_value());
        CHECK(string_from_bytes(*dec_url) == tc.plain);
    }

    // Exercise alphabet entries 62 and 63 (+/ vs -_)
    const std::array<std::byte, 3> special_bytes{
        std::byte{0xFB}, std::byte{0xEF}, std::byte{0xFF}
    };
    const std::string std_special = synapse::detail::encode_base64(special_bytes);
    const std::string url_special = synapse::detail::encode_base64url_nopad(special_bytes);
    CHECK(std_special == "++//");
    CHECK(url_special == "--__");

    const auto std_rt = synapse::detail::decode_base64(std_special);
    REQUIRE(std_rt.has_value());
    CHECK(std::equal(std_rt->begin(), std_rt->end(), special_bytes.begin(), special_bytes.end()));

    const auto url_rt = synapse::detail::decode_base64url_nopad(url_special);
    REQUIRE(url_rt.has_value());
    CHECK(std::equal(url_rt->begin(), url_rt->end(), special_bytes.begin(), special_bytes.end()));

    // Full binary range 0x00..0xFF round-trip
    std::vector<std::byte> all_bytes;
    all_bytes.reserve(256);
    for (int i = 0; i < 256; ++i) {
        all_bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(i)));
    }

    const std::string all_std = synapse::detail::encode_base64(all_bytes);
    CHECK(all_std.size() == synapse::detail::base64_encoded_size(all_bytes.size()));
    const auto all_std_dec = synapse::detail::decode_base64(all_std);
    REQUIRE(all_std_dec.has_value());
    CHECK(*all_std_dec == all_bytes);

    const std::string all_url = synapse::detail::encode_base64url_nopad(all_bytes);
    CHECK(all_url.find('=') == std::string::npos);
    CHECK(all_url.find('+') == std::string::npos);
    CHECK(all_url.find('/') == std::string::npos);
    CHECK(all_url.find('-') != std::string::npos);
    CHECK(all_url.find('_') != std::string::npos);
    const auto all_url_dec = synapse::detail::decode_base64url_nopad(all_url);
    REQUIRE(all_url_dec.has_value());
    CHECK(*all_url_dec == all_bytes);

    // Every length 0..35 round-trip
    for (std::size_t len = 0; len <= 35; ++len) {
        const std::span<const std::byte> slice(all_bytes.data(), len);
        const auto enc1 = synapse::detail::encode_base64(slice);
        const auto dec1 = synapse::detail::decode_base64(enc1);
        REQUIRE(dec1.has_value());
        CHECK(dec1->size() == len);
        CHECK(std::equal(dec1->begin(), dec1->end(), slice.begin(), slice.end()));

        const auto enc2 = synapse::detail::encode_base64url_nopad(slice);
        const auto dec2 = synapse::detail::decode_base64url_nopad(enc2);
        REQUIRE(dec2.has_value());
        CHECK(dec2->size() == len);
        CHECK(std::equal(dec2->begin(), dec2->end(), slice.begin(), slice.end()));
    }
}

TEST_CASE("v050.base64.encoded_size_and_overflow", "[v050][base64]") {
    CHECK(synapse::detail::base64_encoded_size(0) == 0);
    CHECK(synapse::detail::base64_encoded_size(1) == 4);
    CHECK(synapse::detail::base64_encoded_size(2) == 4);
    CHECK(synapse::detail::base64_encoded_size(3) == 4);
    CHECK(synapse::detail::base64_encoded_size(4) == 8);
    CHECK(synapse::detail::base64_encoded_size(24) == 32);

    const std::size_t max_sz = (std::numeric_limits<std::size_t>::max)();
    CHECK(synapse::detail::base64_encoded_size(max_sz) == max_sz);
    CHECK(synapse::detail::base64_encoded_size(max_sz - 1) == max_sz);
    CHECK(synapse::detail::base64_encoded_size(max_sz - 2) == max_sz);
    CHECK(synapse::detail::base64_encoded_size(max_sz / 4 * 3 + 3) == max_sz);
}

TEST_CASE("v050.base64.strict_rejections", "[v050][base64]") {
    const std::string nul_payload("AA\0A", 4);
    const std::string non_ascii_payload("\x80" "AAA", 4);

    const std::vector<std::string_view> bad_standard{
        "A",
        "AB",
        "ABC",
        "Zm9vA",
        "Zm9*",
        "Zm-v",
        "Zm_v",
        "Zm v",
        " Zm9v",
        "Zm9v ",
        "Zm9v\n",
        "Zm9v\r\n",
        "\tZm9v",
        "====",
        "A===",
        "AB=C",
        "=AAA",
        "Zg==Zg==",
        "Zm8=AAAA",
        // Non-canonical trailing bits (2-pad: low 4 bits of char[1] must be 0)
        "Zh==",
        "Zv==",
        "AB==",
        // Non-canonical trailing bits (1-pad: low 2 bits of char[2] must be 0)
        "Zm9=",
        "Zm+=",
        "Zm/=",
        nul_payload,
        non_ascii_payload,
    };

    for (const auto bad : bad_standard) {
        const auto res = synapse::detail::decode_base64(bad);
        CHECK_FALSE(res.has_value());
        if (!res.has_value()) {
            CHECK(res.error().code == synapse::sdk_errc::invalid_schema);
        }
        const auto pub = synapse::from_base64(bad);
        CHECK_FALSE(pub.has_value());
        CHECK_FALSE(synapse::detail::base64_internal::standard_decoded_size_if_valid(bad).has_value());
    }

    const std::vector<std::string_view> bad_url{
        "A",
        "Zm9vA",
        "=",
        "====",
        "Zg==",
        "Zm8=",
        "Zm9=",
        "Zm+v",
        "Zm/v",
        "Zm v",
        "Zm9v\n",
        "Zm9v\t",
        // Non-canonical trailing bits (rem == 2 and rem == 3)
        "Zh",
        "Zv",
        "AB",
        "Zm9",
        "Zm-",
        "Zm_",
        nul_payload,
        non_ascii_payload,
    };

    for (const auto bad : bad_url) {
        const auto res = synapse::detail::decode_base64url_nopad(bad);
        CHECK_FALSE(res.has_value());
        if (!res.has_value()) {
            CHECK(res.error().code == synapse::sdk_errc::invalid_schema);
        }
    }
}

TEST_CASE("v050.mime.valid_and_invalid_media_types", "[v050][mime]") {
    const std::string_view quoted_charset = "application/vnd.api+json; charset=\"utf-8\"";
    const std::string_view escaped_quote = "text/plain; note=\"hello \\\"world\\\" \\\\ ok\"";
    const std::string_view empty_quoted = "text/plain; empty=\"\"";
    const std::string max_valid = "application/" + std::string(244, 'a'); // 12 + 244 = 256
    const std::string too_long = "application/" + std::string(245, 'a');  // 257

    CHECK(synapse::detail::valid_mime_type("text/plain"));
    CHECK(synapse::detail::valid_mime_type("image/svg+xml"));
    CHECK(synapse::detail::valid_mime_type(quoted_charset));
    CHECK(synapse::detail::valid_mime_type(escaped_quote));
    CHECK(synapse::detail::valid_mime_type(empty_quoted));
    CHECK(synapse::detail::valid_mime_type("text/plain; charset=utf-8; version=1.0"));
    CHECK(synapse::detail::valid_mime_type("IMAGE/PNG"));
    CHECK(synapse::detail::valid_mime_type(max_valid));

    const std::string_view unterminated_quote = "text/plain; charset=\"utf-8";
    const std::string_view dangling_escape = "text/plain; charset=\"utf-8\\";
    const std::string_view trailing_after_quote = "text/plain; a=\"b\"extra";
    const std::string_view control_in_quote = "text/plain; a=\"bad\nval\"";
    const std::string_view del_in_quote = "text/plain; a=\"bad\x7fval\"";
    const std::string nul_mime("text/plain\0", 11);

    const std::vector<std::string_view> bad_mimes{
        "",
        "text",
        "text/",
        "/plain",
        "text//plain",
        "text/plain/extra",
        "text /plain",
        "text/ plain",
        " text/plain",
        "text/plain ",
        "text/plain;",
        "text/plain; ",
        "text/plain; ; a=b",
        "text/plain; a",
        "text/plain; a=",
        "text/plain; =b",
        "text/plain; a = b",
        "text/plain; a=b c",
        "text/plain; a=b/c",
        "text/plain\r\n",
        "text/plain\t;a=b",
        "text/plain; a=b ",
        unterminated_quote,
        dangling_escape,
        trailing_after_quote,
        control_in_quote,
        del_in_quote,
        nul_mime,
        too_long,
        "text/\x80plain",
    };

    for (const auto bad : bad_mimes) {
        CHECK_FALSE(synapse::detail::valid_mime_type(bad));
    }

    CHECK(synapse::detail::mime_has_primary_type("image/png", "image"));
    CHECK(synapse::detail::mime_has_primary_type("IMAGE/SVG+XML; charset=utf-8", "image"));
    CHECK(synapse::detail::mime_has_primary_type("Audio/MPEG", "audio"));
    CHECK_FALSE(synapse::detail::mime_has_primary_type("text/html", "image"));
    CHECK_FALSE(synapse::detail::mime_has_primary_type("images/png", "image"));
    CHECK_FALSE(synapse::detail::mime_has_primary_type("image/", "image"));
}

TEST_CASE("v050.mime.icon_size_src_and_struct", "[v050][mime]") {
    CHECK(synapse::detail::valid_icon_size("any"));
    CHECK(synapse::detail::valid_icon_size("1x1"));
    CHECK(synapse::detail::valid_icon_size("48x48"));
    CHECK(synapse::detail::valid_icon_size("128x128"));
    CHECK(synapse::detail::valid_icon_size("99999x99999"));

    const std::vector<std::string_view> bad_sizes{
        "",
        "ANY",
        "any ",
        " 48x48",
        "0x48",
        "48x0",
        "048x48",
        "48x048",
        "100000x48",
        "48x100000",
        "48",
        "48x",
        "x48",
        "48X48",
        "48x48x48",
        "-1x48",
    };
    for (const auto bad : bad_sizes) {
        CHECK_FALSE(synapse::detail::valid_icon_size(bad));
    }

    // Valid icon src values
    CHECK(synapse::detail::valid_icon_src("https://example.com/icon.png", 1024));
    CHECK(synapse::detail::valid_icon_src("HTTP://example.com:8080/icon.svg?v=1#top", 1024));
    CHECK(synapse::detail::valid_icon_src("HTTPS://[::1]/icon.webp", 1024));
    CHECK(synapse::detail::valid_icon_src("https://example.com", 1024));
    CHECK(synapse::detail::valid_icon_src("data:image/png;base64,iVBORw0KGgo=", 1024));
    CHECK(synapse::detail::valid_icon_src("DATA:IMAGE/SVG+XML;charset=utf-8;BASE64,PHN2Zz48L3N2Zz4=", 1024));

    // Exact size boundary checks (including 1/2/3 raw bytes sharing 4-char encoded quantum)
    CHECK(synapse::detail::valid_icon_src("data:image/png;base64,AA==", 1));
    CHECK_FALSE(synapse::detail::valid_icon_src("data:image/png;base64,AAA=", 1)); // 2 decoded bytes > 1
    CHECK(synapse::detail::valid_icon_src("data:image/png;base64,AAA=", 2));
    CHECK_FALSE(synapse::detail::valid_icon_src("data:image/png;base64,AAAA", 2)); // 3 decoded bytes > 2
    CHECK(synapse::detail::valid_icon_src("data:image/png;base64,AAAA", 3));
    CHECK_FALSE(synapse::detail::valid_icon_src("data:image/png;base64,AAAAAA==", 3)); // 4 decoded bytes > 3

    // Oversized data URI rejected before decoding
    const std::string huge_data_uri = "data:image/png;base64," + std::string(4096, 'A');
    CHECK_FALSE(synapse::detail::valid_icon_src(huge_data_uri, 64));

    // Forbidden schemes, malformed URIs, non-image/non-base64 data URIs
    const std::string nul_src("https://example.com/\0icon.png", 29);
    const std::vector<std::string_view> bad_srcs{
        "",
        "javascript:alert(1)",
        "JAVASCRIPT:alert(1)",
        "file:///etc/passwd",
        "ftp://example.com/icon.png",
        "https://",
        "https:///icon.png",
        "https://:443/icon.png",
        "https://user@/icon.png",
        "https://?query=1",
        "https://#frag",
        "https:example.com/icon.png",
        "https://example.com/bad space.png",
        "https://example.com/%ZZ",
        "https://example.com/icon.png\n",
        "https://example.com/\x80icon.png",
        nul_src,
        "data:text/html;base64,PHNjcmlwdD4=",
        "data:application/octet-stream;base64,AAAA",
        "data:image/svg+xml,<svg/>",
        "data:image/png,rawdata",
        "data:image/png;base64",
        "data:image/png;;base64,AAAA",
        "data:image/png;base64,Zh==", // non-canonical trailing bits
        "data:image/png;base64,AAA",  // invalid base64 length
    };
    for (const auto bad : bad_srcs) {
        CHECK_FALSE(synapse::detail::valid_icon_src(bad, 1024));
    }

    // valid_icon full struct checks
    synapse::icon good_icon{
        .src = "https://example.com/logo.svg",
        .mimeType = std::string{"image/svg+xml"},
        .sizes = {"any", "48x48", "128x128"},
        .theme = synapse::icon_theme::dark,
    };
    CHECK(synapse::detail::valid_icon(good_icon, 1024));

    good_icon.theme = synapse::icon_theme::light;
    CHECK(synapse::detail::valid_icon(good_icon, 1024));

    synapse::icon bad_mime = good_icon;
    bad_mime.mimeType = std::string{"text/html"};
    CHECK_FALSE(synapse::detail::valid_icon(bad_mime, 1024));

    synapse::icon bad_size = good_icon;
    bad_size.sizes.push_back("0x32");
    CHECK_FALSE(synapse::detail::valid_icon(bad_size, 1024));

    synapse::icon bad_theme = good_icon;
    bad_theme.theme = static_cast<synapse::icon_theme>(99);
    CHECK_FALSE(synapse::detail::valid_icon(bad_theme, 1024));

    synapse::icon bad_src = good_icon;
    bad_src.src = "javascript:alert(1)";
    CHECK_FALSE(synapse::detail::valid_icon(bad_src, 1024));
}

TEST_CASE("v050.mime.iso8601_and_content_annotations", "[v050][mime]") {
    const std::vector<std::string_view> valid_ts{
        "2025-01-12T15:00:58Z",
        "2025-01-12T15:00:58z",
        "2025-01-12T15:00:58.1Z",
        "2025-01-12T15:00:58.123456789Z",
        "2025-01-12T15:00:58+07:00",
        "2025-01-12T15:00:58-00:00",
        "2025-12-31T23:59:60Z",
        "2024-02-29T00:00:00Z",
        "2000-02-29T12:34:56.789-05:30",
        "0000-01-01T00:00:00+00:00",
    };
    for (const auto ts : valid_ts) {
        CHECK(synapse::detail::valid_iso8601_timestamp(ts));
    }

    const std::vector<std::string_view> invalid_ts{
        "",
        "2023-02-29T00:00:00Z",
        "1900-02-29T00:00:00Z",
        "2024-04-31T00:00:00Z",
        "2024-00-10T00:00:00Z",
        "2024-13-01T00:00:00Z",
        "2024-01-00T00:00:00Z",
        "2024-01-32T00:00:00Z",
        "2024-01-12T24:00:00Z",
        "2024-01-12T00:60:00Z",
        "2024-01-12T00:00:61Z",
        "2024-01-12T00:00:00+24:00",
        "2024-01-12T00:00:00+00:60",
        "2024-01-12T00:00:00+0500",
        "2024-01-12T00:00:00",
        "2024-01-12T00:00:00.Z",
        "2024-01-12 00:00:00Z",
        "2024-01-12T00:00:00Z ",
        "2024-01-12T00:00:00+05:00Z",
    };
    for (const auto ts : invalid_ts) {
        CHECK_FALSE(synapse::detail::valid_iso8601_timestamp(ts));
    }

    synapse::content_annotations empty_ann;
    CHECK(synapse::detail::valid_content_annotations(empty_ann));

    synapse::content_annotations good_ann{
        .audience = {synapse::role::user, synapse::role::assistant},
        .priority = 0.5,
        .lastModified = std::string{"2024-02-29T12:00:00Z"},
    };
    CHECK(synapse::detail::valid_content_annotations(good_ann));

    good_ann.priority = 0.0;
    CHECK(synapse::detail::valid_content_annotations(good_ann));
    good_ann.priority = 1.0;
    CHECK(synapse::detail::valid_content_annotations(good_ann));

    synapse::content_annotations bad_role = good_ann;
    bad_role.audience.push_back(static_cast<synapse::role>(7));
    CHECK_FALSE(synapse::detail::valid_content_annotations(bad_role));

    synapse::content_annotations low_prio = good_ann;
    low_prio.priority = -0.001;
    CHECK_FALSE(synapse::detail::valid_content_annotations(low_prio));

    synapse::content_annotations high_prio = good_ann;
    high_prio.priority = 1.001;
    CHECK_FALSE(synapse::detail::valid_content_annotations(high_prio));

    synapse::content_annotations nan_prio = good_ann;
    nan_prio.priority = std::numeric_limits<double>::quiet_NaN();
    CHECK_FALSE(synapse::detail::valid_content_annotations(nan_prio));

    synapse::content_annotations inf_prio = good_ann;
    inf_prio.priority = std::numeric_limits<double>::infinity();
    CHECK_FALSE(synapse::detail::valid_content_annotations(inf_prio));

    synapse::content_annotations neg_inf_prio = good_ann;
    neg_inf_prio.priority = -std::numeric_limits<double>::infinity();
    CHECK_FALSE(synapse::detail::valid_content_annotations(neg_inf_prio));

    synapse::content_annotations bad_ts = good_ann;
    bad_ts.lastModified = std::string{"2023-02-29T12:00:00Z"};
    CHECK_FALSE(synapse::detail::valid_content_annotations(bad_ts));
}

TEST_CASE("v050.pagination.crc32_and_cursor_codec", "[v050][pagination]") {
    const auto empty_bytes = bytes_from_string("");
    const auto check_bytes = bytes_from_string("123456789");
    CHECK(synapse::detail::crc32_ieee(empty_bytes) == 0x00000000u);
    CHECK(synapse::detail::crc32_ieee(check_bytes) == 0xCBF43926u);

    const std::array<synapse::detail::list_method, 4> all_methods{
        synapse::detail::list_method::tools,
        synapse::detail::list_method::resources,
        synapse::detail::list_method::resource_templates,
        synapse::detail::list_method::prompts,
    };

    const std::uint64_t max_u64 = (std::numeric_limits<std::uint64_t>::max)();
    const std::array<std::uint64_t, 3> offsets{1u, 42u, max_u64 - 1u};
    const std::array<std::uint64_t, 3> generations{0u, 1u, 0x123456789ABCDEF0ULL};

    for (const auto method : all_methods) {
        for (const auto offset : offsets) {
            for (const auto gen : generations) {
                const auto encoded = synapse::detail::encode_cursor(method, offset, gen);
                REQUIRE(encoded.has_value());
                CHECK(encoded->size() == synapse::detail::cursor_encoded_chars);

                const auto decoded = synapse::detail::decode_cursor(*encoded, method, gen);
                REQUIRE(decoded.has_value());
                CHECK(decoded->method == method);
                CHECK(decoded->generation == gen);
                CHECK(decoded->offset == offset);

                // Cross-method rejection
                for (const auto other : all_methods) {
                    if (other != method) {
                        CHECK_FALSE(synapse::detail::decode_cursor(*encoded, other, gen).has_value());
                    }
                }
                // Wrong generation rejection
                CHECK_FALSE(synapse::detail::decode_cursor(*encoded, method, gen ^ 1u).has_value());
            }
        }
    }

    // Flip EVERY single bit (192/192) of the 24-byte payload and verify rejection
    const auto base_token = synapse::detail::encode_cursor(synapse::detail::list_method::tools, 42u, 0u);
    REQUIRE(base_token.has_value());
    const auto base_raw = synapse::detail::decode_base64url_nopad(*base_token);
    REQUIRE(base_raw.has_value());
    REQUIRE(base_raw->size() == synapse::detail::cursor_raw_bytes);

    std::size_t rejected_flips = 0;
    for (std::size_t byte_idx = 0; byte_idx < synapse::detail::cursor_raw_bytes; ++byte_idx) {
        for (unsigned bit = 0; bit < 8u; ++bit) {
            auto mutated = *base_raw;
            mutated[byte_idx] ^= static_cast<std::byte>(1u << bit);
            const std::string mutated_token = synapse::detail::encode_base64url_nopad(mutated);
            const auto res = synapse::detail::decode_cursor(mutated_token, synapse::detail::list_method::tools, 0u);
            if (!res.has_value()) {
                ++rejected_flips;
            }
        }
    }
    CHECK(rejected_flips == 192u);

    // Reject offset == 0 and invalid method on encode
    CHECK_FALSE(synapse::detail::encode_cursor(synapse::detail::list_method::tools, 0u, 0u).has_value());
    CHECK_FALSE(synapse::detail::encode_cursor(static_cast<synapse::detail::list_method>(0), 1u, 0u).has_value());
    CHECK_FALSE(synapse::detail::encode_cursor(static_cast<synapse::detail::list_method>(5), 1u, 0u).has_value());

    // Reject crafted valid-CRC32 cursors with invalid fields
    const std::string bad_magic = make_crafted_cursor('S', 'X', 1, 1, 0, 1);
    const std::string bad_ver0 = make_crafted_cursor('S', 'C', 0, 1, 0, 1);
    const std::string bad_ver2 = make_crafted_cursor('S', 'C', 2, 1, 0, 1);
    const std::string bad_meth0 = make_crafted_cursor('S', 'C', 1, 0, 0, 1);
    const std::string bad_meth5 = make_crafted_cursor('S', 'C', 1, 5, 0, 1);
    const std::string zero_offset = make_crafted_cursor('S', 'C', 1, 1, 0, 0);
    const std::string nonzero_gen = make_crafted_cursor('S', 'C', 1, 1, 9, 1);

    CHECK_FALSE(synapse::detail::decode_cursor(bad_magic, synapse::detail::list_method::tools, 0u).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(bad_ver0, synapse::detail::list_method::tools, 0u).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(bad_ver2, synapse::detail::list_method::tools, 0u).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(bad_meth0, synapse::detail::list_method::tools, 0u).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(bad_meth5, synapse::detail::list_method::tools, 0u).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(zero_offset, synapse::detail::list_method::tools, 0u).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(nonzero_gen, synapse::detail::list_method::tools, 0u).has_value());

    // Reject malformed token lengths and encodings
    CHECK_FALSE(synapse::detail::decode_cursor("", synapse::detail::list_method::tools).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(base_token->substr(0, 31), synapse::detail::list_method::tools).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor(*base_token + "A", synapse::detail::list_method::tools).has_value());
    CHECK_FALSE(synapse::detail::decode_cursor("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", synapse::detail::list_method::tools).has_value());
}

TEST_CASE("v050.pagination.paginate_static_traversal_and_bounds", "[v050][pagination]") {
    using synapse::detail::list_method;

    // Pagination disabled (page_size == nullopt)
    const auto unpaginated = synapse::detail::paginate_static(10, std::nullopt, std::nullopt, list_method::tools);
    REQUIRE(unpaginated.has_value());
    CHECK(unpaginated->begin == 0);
    CHECK(unpaginated->end == 10);
    CHECK_FALSE(unpaginated->next_cursor.has_value());

    const auto some_cursor = synapse::detail::encode_cursor(list_method::tools, 1u);
    REQUIRE(some_cursor.has_value());
    CHECK_FALSE(synapse::detail::paginate_static(
                    10, std::nullopt, std::optional<std::string_view>{*some_cursor}, list_method::tools)
                    .has_value());

    // page_size == 0 rejected
    CHECK_FALSE(synapse::detail::paginate_static(10, std::size_t{0}, std::nullopt, list_method::tools).has_value());

    // Empty collection
    const auto empty_page = synapse::detail::paginate_static(0, std::size_t{3}, std::nullopt, list_method::resources);
    REQUIRE(empty_page.has_value());
    CHECK(empty_page->begin == 0);
    CHECK(empty_page->end == 0);
    CHECK_FALSE(empty_page->next_cursor.has_value());

    // Cursor on empty collection rejected
    const auto res_cursor = synapse::detail::encode_cursor(list_method::resources, 1u);
    REQUIRE(res_cursor.has_value());
    CHECK_FALSE(synapse::detail::paginate_static(
                    0, std::size_t{3}, std::optional<std::string_view>{*res_cursor}, list_method::resources)
                    .has_value());

    // Full multi-page traversal: non-multiple (7 items, page_size 3 -> 3, 3, 1)
    {
        std::vector<std::size_t> visited;
        std::optional<std::string> cursor;
        std::size_t pages = 0;
        do {
            const std::optional<std::string_view> cursor_view =
                cursor.has_value() ? std::optional<std::string_view>{*cursor} : std::nullopt;
            const auto page = synapse::detail::paginate_static(7, std::size_t{3}, cursor_view, list_method::tools);
            REQUIRE(page.has_value());
            for (std::size_t i = page->begin; i < page->end; ++i) {
                visited.push_back(i);
            }
            cursor = page->next_cursor;
            ++pages;
        } while (cursor.has_value());

        CHECK(pages == 3);
        REQUIRE(visited.size() == 7);
        for (std::size_t i = 0; i < 7; ++i) {
            CHECK(visited[i] == i);
        }
    }

    // Full multi-page traversal: exact multiple (6 items, page_size 3 -> 3, 3)
    {
        std::vector<std::size_t> visited;
        std::optional<std::string> cursor;
        std::size_t pages = 0;
        do {
            const std::optional<std::string_view> cursor_view =
                cursor.has_value() ? std::optional<std::string_view>{*cursor} : std::nullopt;
            const auto page = synapse::detail::paginate_static(6, std::size_t{3}, cursor_view, list_method::prompts);
            REQUIRE(page.has_value());
            for (std::size_t i = page->begin; i < page->end; ++i) {
                visited.push_back(i);
            }
            cursor = page->next_cursor;
            ++pages;
        } while (cursor.has_value());

        CHECK(pages == 2);
        REQUIRE(visited.size() == 6);
        for (std::size_t i = 0; i < 6; ++i) {
            CHECK(visited[i] == i);
        }
    }

    // Out-of-range offset (offset == total and offset > total) rejected
    const auto at_end = synapse::detail::encode_cursor(list_method::tools, 7u);
    const auto past_end = synapse::detail::encode_cursor(list_method::tools, 8u);
    REQUIRE(at_end.has_value());
    REQUIRE(past_end.has_value());
    CHECK_FALSE(synapse::detail::paginate_static(
                    7, std::size_t{3}, std::optional<std::string_view>{*at_end}, list_method::tools)
                    .has_value());
    CHECK_FALSE(synapse::detail::paginate_static(
                    7, std::size_t{3}, std::optional<std::string_view>{*past_end}, list_method::tools)
                    .has_value());

    // Cross-method and wrong-generation rejection through paginate_static
    const auto prompt_cursor = synapse::detail::encode_cursor(list_method::prompts, 2u, 0u);
    const auto gen1_cursor = synapse::detail::encode_cursor(list_method::tools, 2u, 1u);
    REQUIRE(prompt_cursor.has_value());
    REQUIRE(gen1_cursor.has_value());
    CHECK_FALSE(synapse::detail::paginate_static(
                    7, std::size_t{3}, std::optional<std::string_view>{*prompt_cursor}, list_method::tools, 0u)
                    .has_value());
    CHECK_FALSE(synapse::detail::paginate_static(
                    7, std::size_t{3}, std::optional<std::string_view>{*gen1_cursor}, list_method::tools, 0u)
                    .has_value());
}

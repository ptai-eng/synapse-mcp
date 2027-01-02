#include <catch2/catch_test_macros.hpp>

#include <synapse/detail/frame_sink.hpp>
#include <synapse/protocol.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

namespace {

thread_local bool track_allocs = false;
thread_local std::size_t max_single_alloc = 0;

struct alloc_scope {
    alloc_scope() noexcept {
        max_single_alloc = 0;
        track_allocs = true;
    }
    ~alloc_scope() noexcept {
        track_allocs = false;
    }
};

} // namespace

#if defined(__GNUC__) && !defined(__clang__)
#define SYNAPSE_FS_NOINLINE __attribute__((noinline))
#else
#define SYNAPSE_FS_NOINLINE
#endif

SYNAPSE_FS_NOINLINE void* operator new(std::size_t size) {
    if (track_allocs && size > max_single_alloc) {
        max_single_alloc = size;
    }
    if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc{};
}

SYNAPSE_FS_NOINLINE void operator delete(void* ptr) noexcept { std::free(ptr); }
SYNAPSE_FS_NOINLINE void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }

TEST_CASE("v070.oracle.frame_sink.byte_exact_and_boundaries", "[v070][oracle][frame_sink]") {
    using json = nlohmann::json;

    synapse::response r_ok;
    r_ok.id = std::int64_t{42};
    r_ok.result = json{{"text", "héllo 🌍 \t\n\r \"quoted\" \\ slash"}};

    synapse::response r_uint;
    r_uint.id = std::uint64_t{18446744073709551615ULL};
    r_uint.result = json::object();

    synapse::response r_str_id;
    r_str_id.id = std::string("req-\"1\"");
    r_str_id.result = json::array({1, -0.0, nullptr, true});

    synapse::response r_err;
    r_err.id = nullptr;
    r_err.err = synapse::error{-32051, "Rate limited"};
    r_err.err->data = json{{"reason", "rate_limited"}, {"scope", "tool"}};

    synapse::response r_err_nodata;
    r_err_nodata.id = std::int64_t{-7};
    r_err_nodata.err = synapse::error{-32603, "Internal error"};

    const std::vector<synapse::response> replies = {r_ok, r_uint, r_str_id, r_err, r_err_nodata};
    for (const auto& reply : replies) {
        const std::string expected_json = json(reply).dump();
        const std::string expected_frame = expected_json + "\n";
        const std::size_t limit = expected_json.size();

        // Exact boundary: limit - 1 fails, limit and limit + 1 succeed byte-for-byte.
        CHECK_FALSE(synapse::detail::frame_sink::encode(reply, limit - 1).has_value());
        auto at_limit = synapse::detail::frame_sink::encode(reply, limit);
        REQUIRE(at_limit.has_value());
        CHECK(*at_limit == expected_frame);
        CHECK(at_limit->size() == limit + 1);
        CHECK(at_limit->back() == '\n');

        auto above = synapse::detail::frame_sink::encode(reply, limit + 1);
        REQUIRE(above.has_value());
        CHECK(*above == expected_frame);
    }

    // Embedded NUL & \uXXXX escaping boundary.
    const json nul_obj = {{"s", std::string("a\0b\x01\x1f", 5)}};
    const std::string nul_expected = nul_obj.dump();
    CHECK_FALSE(synapse::detail::frame_sink::encode(nul_obj, nul_expected.size() - 1).has_value());
    auto nul_encoded = synapse::detail::frame_sink::encode(nul_obj, nul_expected.size());
    REQUIRE(nul_encoded.has_value());
    CHECK(*nul_encoded == nul_expected + "\n");
}

TEST_CASE("v070.oracle.frame_sink.no_allocation_beyond_limit_plus_one", "[v070][oracle][frame_sink]") {
    using json = nlohmann::json;

    synapse::response oversized;
    oversized.id = std::int64_t{1};
    oversized.result = json{{"blob", std::string(128'000, 'Z')}};

    constexpr std::size_t k_limit = 256;
    std::size_t observed_max = 0;
    std::optional<std::string> encoded;
    {
        alloc_scope scope;
        encoded = synapse::detail::frame_sink::encode(oversized, k_limit);
        observed_max = max_single_alloc;
    }
    CHECK_FALSE(encoded.has_value());
    // Vendored nlohmann::detail::serializer 3.11.3 unconditionally allocates
    // indent_string(512, ' ') (513 B on libstdc++, rounded to 528 B on MSVC Debug);
    // frame_sink itself never allocates past limit + 1 (and never near 128 KiB).
    CHECK(observed_max <= 528);

    // At k_limit = 1024, even including serializer's fixed 513-byte indent_string,
    // a 128 KiB payload never triggers any allocation past k_limit + 16.
    constexpr std::size_t k_limit_1k = 1024;
    std::size_t observed_max_1k = 0;
    {
        alloc_scope scope;
        encoded = synapse::detail::frame_sink::encode(oversized, k_limit_1k);
        observed_max_1k = max_single_alloc;
    }
    CHECK_FALSE(encoded.has_value());
    CHECK(observed_max_1k <= k_limit_1k + 16);

    // Fallback sanitized frames (internal_error and tool_failure) fit cleanly inside k_limit.
    synapse::response fallback;
    fallback.id = std::int64_t{1};
    fallback.err = synapse::error{-32603, "Internal error"};
    auto fb = synapse::detail::frame_sink::encode(fallback, k_limit);
    REQUIRE(fb.has_value());
    CHECK(*fb == json(fallback).dump() + "\n");

    synapse::response tool_fb;
    tool_fb.id = std::int64_t{1};
    tool_fb.result = json{{"content", json::array({{{"type", "text"}, {"text", "Tool output rejected"}}})},
                          {"isError", true}};
    auto tfb = synapse::detail::frame_sink::encode(tool_fb, k_limit);
    REQUIRE(tfb.has_value());
    CHECK(*tfb == json(tool_fb).dump() + "\n");
}

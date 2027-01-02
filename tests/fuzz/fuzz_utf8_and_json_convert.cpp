#include <synapse/detail/schema_validator.hpp>
#include <synapse/detail/stdio_framer.hpp>
#include <synapse/detail/utf8.hpp>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {

inline void fuzz_check(bool condition) noexcept {
    if (!condition) {
        std::abort();
    }
}

bool nlohmann_accepts_utf8(std::string_view sv) {
    try {
        (void)nlohmann::json(sv).dump();
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    try {
        const std::string_view raw(reinterpret_cast<const char*>(data), size);

        // 1. Differential fuzzing of zero-alloc UTF-8 validators.
        const bool fast_utf8 = synapse::detail::valid_utf8(raw);
        const bool fast_text = synapse::detail::valid_text_utf8(raw);
        fuzz_check(fast_utf8 == nlohmann_accepts_utf8(raw));
        if (fast_text) {
            fuzz_check(fast_utf8);
            for (const unsigned char ch : raw) {
                fuzz_check(!((ch < 0x20 && ch != '\t' && ch != '\n' && ch != '\r') || ch == 0x7F));
            }
        }

        // 2. Bounded JSON parse -> direct schema_backend::try_convert() invariants.
        const auto frame = synapse::detail::parse_json_frame(raw, 1025);
        if (frame.status == synapse::detail::frame_parse_status::message) {
            const auto converted = synapse::detail::schema_backend::try_convert(frame.value, 1024);
            const bool repr = synapse::detail::schema_backend::representable(frame.value);
            if (!repr) {
                fuzz_check(!converted.has_value());
            }
            // Exercise bounded depth explicitly when input contains deeply nested arrays/objects.
            if (converted.has_value()) {
                fuzz_check(converted->type() == synapse::detail::schema_backend::try_convert(frame.value, 1024)->type());
            }
        }
    } catch (...) {
        // Uncaught exceptions indicate a contract violation in noexcept/expected paths.
        std::abort();
    }
    return 0;
}

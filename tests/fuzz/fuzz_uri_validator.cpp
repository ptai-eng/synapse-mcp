#include <synapse/detail/uri.hpp>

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

inline bool is_ascii_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

inline bool is_ascii_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

inline bool is_ascii_hex(char ch) noexcept {
    return is_ascii_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view uri(reinterpret_cast<const char*>(data), size);
    const bool valid = synapse::detail::valid_resource_uri(uri);
    fuzz_check(synapse::detail::valid_resource_uri(uri) == valid);

    if (!valid) {
        return 0;
    }

    // Structural and security invariants guaranteed for every accepted URI.
    fuzz_check(!uri.empty());
    fuzz_check(is_ascii_alpha(uri.front()));

    const auto colon = uri.find(':');
    fuzz_check(colon != std::string_view::npos && colon >= 1);
    for (std::size_t i = 1; i < colon; ++i) {
        const char ch = uri[i];
        fuzz_check(is_ascii_alpha(ch) || is_ascii_digit(ch) ||
                   ch == '+' || ch == '-' || ch == '.');
    }

    std::size_t fragment_markers = 0;
    for (std::size_t i = 0; i < uri.size(); ++i) {
        const unsigned char byte = static_cast<unsigned char>(uri[i]);
        fuzz_check(byte > 0x20u && byte < 0x7Fu);
        const char ch = uri[i];
        fuzz_check(std::string_view("\\<>\"{}|^`").find(ch) == std::string_view::npos);
        if (ch == '#') {
            ++fragment_markers;
            fuzz_check(fragment_markers <= 1);
        } else if (ch == '%') {
            fuzz_check(uri.size() - i >= 3);
            fuzz_check(is_ascii_hex(uri[i + 1]) && is_ascii_hex(uri[i + 2]));
        }
    }

    // Mutating any accepted URI with control chars, spaces, invalid percent
    // encoding, or non-ASCII bytes must always be rejected.
    if (size <= 4096) {
        std::string mutated;
        mutated.reserve(size + 3);
        static constexpr char nul = '\0';
        const std::string_view poison_suffixes[] = {
            std::string_view(&nul, 1),
            std::string_view("\n", 1),
            std::string_view("\r", 1),
            std::string_view(" ", 1),
            std::string_view("\x1b", 1),
            std::string_view("%2", 2),
            std::string_view("%ZZ", 3),
            std::string_view("\x80", 1),
        };
        for (const auto suffix : poison_suffixes) {
            mutated.assign(uri);
            mutated.append(suffix);
            fuzz_check(!synapse::detail::valid_resource_uri(mutated));
        }
    }

    return 0;
}

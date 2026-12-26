#include <synapse/detail/stdio_framer.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace {

inline void fuzz_check(bool condition) noexcept {
    if (!condition) {
        std::abort();
    }
}

struct framing_trace {
    synapse::detail::framer_status status = synapse::detail::framer_status::ok;
    std::vector<nlohmann::json> messages;
    std::size_t parse_errors = 0;

    bool operator==(const framing_trace& other) const = default;
};

framing_trace run_chunked(std::span<const char> payload,
                          std::size_t max_frame_bytes,
                          std::size_t max_json_depth,
                          std::span<const std::size_t> chunk_pattern) {
    synapse::detail::stdio_framer framer(max_frame_bytes, max_json_depth);
    const auto expected_diagnostic = synapse::detail::parse_error_diagnostic();
    framing_trace trace;

    auto on_message = [&](const nlohmann::json& value) {
        trace.messages.push_back(value);
        return true;
    };
    auto on_parse_error = [&](const nlohmann::json& diagnostic) {
        fuzz_check(diagnostic == expected_diagnostic);
        ++trace.parse_errors;
        return true;
    };

    std::size_t offset = 0;
    std::size_t step = 0;
    while (offset < payload.size()) {
        const std::size_t chunk_len = chunk_pattern.empty()
            ? (payload.size() - offset)
            : (std::min)(chunk_pattern[step % chunk_pattern.size()], payload.size() - offset);
        fuzz_check(chunk_len > 0);
        ++step;
        trace.status = framer.feed(payload.subspan(offset, chunk_len), on_message, on_parse_error);
        fuzz_check(framer.buffered_bytes() <= max_frame_bytes);
        offset += chunk_len;
        if (trace.status != synapse::detail::framer_status::ok) {
            break;
        }
    }

    if (trace.status == synapse::detail::framer_status::ok) {
        trace.status = framer.finish(on_message, on_parse_error);
        fuzz_check(framer.buffered_bytes() <= max_frame_bytes);
    }

    if (trace.status == synapse::detail::framer_status::protocol_limit) {
        fuzz_check(framer.limit_exceeded());
        static constexpr std::array<char, 1> extra{'\n'};
        const auto latched = framer.feed(extra, on_message, on_parse_error);
        fuzz_check(latched == synapse::detail::framer_status::protocol_limit);
        const auto latched_finish = framer.finish(on_message, on_parse_error);
        fuzz_check(latched_finish == synapse::detail::framer_status::protocol_limit);
    }

    return trace;
}

void exercise_stop_paths(std::span<const char> payload,
                         std::size_t max_frame_bytes,
                         std::size_t max_json_depth,
                         std::size_t stop_after_bytes) {
    // Exercise early stop_requested() mid-stream.
    {
        synapse::detail::stdio_framer framer(max_frame_bytes, max_json_depth);
        std::size_t seen = 0;
        const auto status = framer.feed(
            payload,
            [](const nlohmann::json&) { return true; },
            [](const nlohmann::json&) { return true; },
            [&]() noexcept { return seen++ >= stop_after_bytes; });
        fuzz_check(framer.buffered_bytes() <= max_frame_bytes);
        fuzz_check(status == synapse::detail::framer_status::stopped ||
                   status == synapse::detail::framer_status::protocol_limit ||
                   status == synapse::detail::framer_status::ok);
    }

    // Exercise callback returning false on first message or parse error.
    {
        synapse::detail::stdio_framer framer(max_frame_bytes, max_json_depth);
        auto status = framer.feed(
            payload,
            [](const nlohmann::json&) { return false; },
            [](const nlohmann::json&) { return false; });
        if (status == synapse::detail::framer_status::ok) {
            status = framer.finish(
                [](const nlohmann::json&) { return false; },
                [](const nlohmann::json&) { return false; });
        }
        fuzz_check(framer.buffered_bytes() <= max_frame_bytes);
        fuzz_check(status == synapse::detail::framer_status::stopped ||
                   status == synapse::detail::framer_status::protocol_limit ||
                   status == synapse::detail::framer_status::ok);
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    try {
        const auto raw = std::span<const char>(reinterpret_cast<const char*>(data), size);

        // Pass 1: Fuzz the complete raw payload with production-style limits
        // and verify chunk-split invariance.
        static constexpr std::array<std::size_t, 1> one_byte_chunks{1};
        static constexpr std::array<std::size_t, 5> large_chunks{1, 7, 13, 64, 257};
        const auto raw_ref = run_chunked(raw, 65536, 64, {});
        const auto raw_split = run_chunked(
            raw, 65536, 64,
            size <= 4096 ? std::span<const std::size_t>(one_byte_chunks)
                         : std::span<const std::size_t>(large_chunks));
        fuzz_check(raw_ref == raw_split);

        // Pass 2: Derive tight frame/depth limits and chunking schedules from
        // leading control bytes so small-boundary states get deep coverage.
        if (size >= 2) {
            static constexpr std::array<std::size_t, 16> frame_limits{
                0, 1, 2, 7, 8, 16, 32, 64, 128, 256, 1024, 4096, 16384, 65536, 65536, 65536
            };
            static constexpr std::array<std::size_t, 16> depth_limits{
                0, 1, 2, 3, 4, 8, 16, 32, 64, 64, 64, 64, 64, 64, 64, 64
            };
            const std::size_t max_frame_bytes = frame_limits[data[0] & 0x0Fu];
            const std::size_t max_json_depth = depth_limits[(data[0] >> 4u) & 0x0Fu];
            const auto payload = raw.subspan(2);

            const std::size_t custom_step = static_cast<std::size_t>(data[1] >> 3u) + 1u;
            std::vector<std::size_t> pattern;
            switch (data[1] & 0x07u) {
                case 0: break; // single chunk
                case 1: pattern = {1}; break;
                case 2: pattern = {2}; break;
                case 3: pattern = {3}; break;
                case 4: pattern = {7}; break;
                case 5: pattern = {1, 5, 2, 13}; break;
                case 6: pattern = {1, 1, 2, 3, 5, 8}; break;
                default: pattern = {custom_step}; break;
            }
            if (payload.size() > 4096 && pattern.size() == 1 && pattern[0] < 8) {
                pattern = {1, 7, 19, 64, 257};
            }

            const auto cfg_ref = run_chunked(payload, max_frame_bytes, max_json_depth, {});
            const auto cfg_split = run_chunked(payload, max_frame_bytes, max_json_depth, pattern);
            fuzz_check(cfg_ref == cfg_split);

            exercise_stop_paths(payload, max_frame_bytes, max_json_depth,
                                payload.empty() ? 0u : (custom_step % (payload.size() + 1u)));
        }
    } catch (...) {
        std::abort();
    }
    return 0;
}

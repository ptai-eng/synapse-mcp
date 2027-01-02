#include <synapse/detail/schema_validator.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/server.hpp>
#include <synapse/transport.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <new>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace {

using json = nlohmann::json;
using steady_clock = std::chrono::steady_clock;

// Global replaceable allocation counters (atomic/relaxed for TSan safety).
// Counts C++ operator new calls; raw libc/runtime allocations (such as
// __cxa_allocate_exception) are not included.
std::atomic<bool> g_count_allocs{false};
std::atomic<std::uint64_t> g_alloc_count{0};
std::atomic<std::uint64_t> g_alloc_bytes{0};

void record_alloc(std::size_t size) noexcept {
    if (g_count_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
        g_alloc_bytes.fetch_add(static_cast<std::uint64_t>(size), std::memory_order_relaxed);
    }
}

void* checked_malloc(std::size_t size) noexcept {
    return std::malloc(size == 0 ? 1 : size);
}

void* checked_aligned_malloc(std::size_t size, std::size_t alignment) noexcept {
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    if (size == 0) size = alignment;
#if defined(_WIN32)
    return _aligned_malloc(size, alignment);
#else
    void* ptr = nullptr;
    if (::posix_memalign(&ptr, alignment, size) != 0) return nullptr;
    return ptr;
#endif
}

void checked_aligned_free(void* ptr) noexcept {
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

struct alloc_scope {
    alloc_scope() noexcept {
        g_alloc_count.store(0, std::memory_order_relaxed);
        g_alloc_bytes.store(0, std::memory_order_relaxed);
        g_count_allocs.store(true, std::memory_order_relaxed);
    }
    ~alloc_scope() { g_count_allocs.store(false, std::memory_order_relaxed); }
    alloc_scope(const alloc_scope&) = delete;
    alloc_scope& operator=(const alloc_scope&) = delete;
    [[nodiscard]] std::uint64_t count() const noexcept {
        return g_alloc_count.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t bytes() const noexcept {
        return g_alloc_bytes.load(std::memory_order_relaxed);
    }
};

} // namespace

#if defined(_MSC_VER)
#define SYNAPSE_BENCH_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define SYNAPSE_BENCH_NOINLINE __attribute__((noinline))
#else
#define SYNAPSE_BENCH_NOINLINE
#endif

SYNAPSE_BENCH_NOINLINE void* operator new(std::size_t size) {
    record_alloc(size);
    if (void* ptr = checked_malloc(size)) return ptr;
    throw std::bad_alloc();
}
SYNAPSE_BENCH_NOINLINE void* operator new[](std::size_t size) {
    record_alloc(size);
    if (void* ptr = checked_malloc(size)) return ptr;
    throw std::bad_alloc();
}
SYNAPSE_BENCH_NOINLINE void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    record_alloc(size);
    return checked_malloc(size);
}
SYNAPSE_BENCH_NOINLINE void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    record_alloc(size);
    return checked_malloc(size);
}
SYNAPSE_BENCH_NOINLINE void* operator new(std::size_t size, std::align_val_t alignment) {
    record_alloc(size);
    if (void* ptr = checked_aligned_malloc(size, static_cast<std::size_t>(alignment))) return ptr;
    throw std::bad_alloc();
}
SYNAPSE_BENCH_NOINLINE void* operator new[](std::size_t size, std::align_val_t alignment) {
    record_alloc(size);
    if (void* ptr = checked_aligned_malloc(size, static_cast<std::size_t>(alignment))) return ptr;
    throw std::bad_alloc();
}
SYNAPSE_BENCH_NOINLINE void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    record_alloc(size);
    return checked_aligned_malloc(size, static_cast<std::size_t>(alignment));
}
SYNAPSE_BENCH_NOINLINE void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    record_alloc(size);
    return checked_aligned_malloc(size, static_cast<std::size_t>(alignment));
}
SYNAPSE_BENCH_NOINLINE void operator delete(void* ptr) noexcept { std::free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete[](void* ptr) noexcept { std::free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete(void* ptr, std::align_val_t) noexcept { checked_aligned_free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete[](void* ptr, std::align_val_t) noexcept { checked_aligned_free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { checked_aligned_free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { checked_aligned_free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { checked_aligned_free(ptr); }
SYNAPSE_BENCH_NOINLINE void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { checked_aligned_free(ptr); }

namespace {

template <class T>
inline void do_not_optimize(const T& value) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : : "r,m"(value) : "memory");
#else
    static volatile const T* sink = nullptr;
    sink = &value;
#endif
}

struct stats {
    double min = 0.0;
    double median = 0.0;
    double max = 0.0;
};

stats summarize(std::vector<double> values) {
    if (values.empty()) return {};
    std::sort(values.begin(), values.end());
    const auto n = values.size();
    const double med = (n % 2 == 1) ? values[n / 2] : 0.5 * (values[n / 2 - 1] + values[n / 2]);
    return stats{values.front(), med, values.back()};
}

double percentile(std::vector<double> values, double p) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double rank = p * static_cast<double>(values.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(rank));
    const auto hi = static_cast<std::size_t>(std::ceil(rank));
    if (lo == hi) return values[lo];
    const double t = rank - static_cast<double>(lo);
    return values[lo] * (1.0 - t) + values[hi] * t;
}

double ns_since(steady_clock::time_point start, steady_clock::time_point end) {
    return std::chrono::duration<double, std::nano>(end - start).count();
}

struct cli_options {
    int repeats = 5;
    int warmup = 1;
    bool json_output = false;
    std::string bench = "all";
};

std::optional<int> parse_positive_int(const char* text) {
    if (!text || *text == '\0') return std::nullopt;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (!end || *end != '\0' || value <= 0 || value > 1000) return std::nullopt;
    return static_cast<int>(value);
}

std::optional<cli_options> parse_cli(int argc, char** argv) {
    cli_options opts;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--json") {
            opts.json_output = true;
        } else if (arg == "--repeats" && i + 1 < argc) {
            auto parsed = parse_positive_int(argv[++i]);
            if (!parsed) return std::nullopt;
            opts.repeats = *parsed;
        } else if (arg == "--warmup" && i + 1 < argc) {
            char* end = nullptr;
            const long value = std::strtol(argv[++i], &end, 10);
            if (!end || *end != '\0' || value < 0 || value > 100) return std::nullopt;
            opts.warmup = static_cast<int>(value);
        } else if (arg == "--bench" && i + 1 < argc) {
            opts.bench = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: synapse_bench [--repeats N] [--warmup N] [--json] [--bench NAME]\n"
                      << "  NAME: all, bench1, bench2, bench3, bench3_128, bench3_8k, bench3_900k, bench4, bench5a, bench5b\n";
            std::exit(0);
        } else {
            return std::nullopt;
        }
    }
    return opts;
}

bool want_bench(const cli_options& opts, std::string_view name) {
    if (opts.bench == "all") return true;
    if (opts.bench == "bench3" && name.starts_with("bench3_")) return true;
    return opts.bench == name;
}

// ---------- Memory / CPU / Wakeup helpers ----------

struct proc_memory {
    std::uint64_t vm_rss_kib = 0;
    std::uint64_t vm_hwm_kib = 0;
    std::uint64_t ru_maxrss_kib = 0;
};

proc_memory read_memory() {
    proc_memory mem;
#if defined(__linux__)
    std::ifstream status("/proc/self/status");
    std::string key;
    while (status >> key) {
        if (key == "VmRSS:") {
            status >> mem.vm_rss_kib;
        } else if (key == "VmHWM:") {
            status >> mem.vm_hwm_kib;
        }
        std::string rest;
        std::getline(status, rest);
    }
#endif
#if defined(__unix__) || defined(__APPLE__)
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
        mem.ru_maxrss_kib = static_cast<std::uint64_t>(ru.ru_maxrss / 1024);
#else
        mem.ru_maxrss_kib = static_cast<std::uint64_t>(ru.ru_maxrss);
#endif
    }
#endif
    return mem;
}

struct thread_switches {
    std::uint64_t voluntary = 0;
    std::uint64_t nonvoluntary = 0;
    std::uint64_t thread_count = 0;
};

thread_switches read_other_thread_switches() {
    thread_switches out;
#if defined(__linux__)
    const auto self_tid = std::to_string(static_cast<long>(::syscall(SYS_gettid)));
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task", ec)) {
        ++out.thread_count;
        const auto tid = entry.path().filename().string();
        if (tid == self_tid) continue;
        std::ifstream status(entry.path() / "status");
        std::string key;
        while (status >> key) {
            std::uint64_t val = 0;
            if (key == "voluntary_ctxt_switches:" && (status >> val)) {
                out.voluntary += val;
            } else if (key == "nonvoluntary_ctxt_switches:" && (status >> val)) {
                out.nonvoluntary += val;
            }
            std::string rest;
            std::getline(status, rest);
        }
    }
#endif
    return out;
}

double read_process_cpu_ms() {
#if defined(__unix__) || defined(__APPLE__)
    struct timespec ts{};
    if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == 0) {
        return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1.0e6;
    }
#endif
    return 0.0;
}

// ---------- Bench 1: valid_text ----------

std::string make_valid_text_input(std::size_t size, std::string_view kind) {
    std::string out;
    out.reserve(size);
    if (kind == "ascii") {
        constexpr std::string_view pattern = "The quick brown fox jumps over 1234567890 lazy dogs.\n\t";
        while (out.size() < size) {
            const auto take = (std::min)(pattern.size(), size - out.size());
            out.append(pattern.data(), take);
        }
    } else if (kind == "utf8") {
        // Mix of 2-byte, 3-byte, and 4-byte UTF-8 sequences plus ASCII.
        constexpr std::string_view unit = "caf\xC3\xA9-\xE4\xB8\xAD\xE6\x96\x87-\xF0\x9F\x98\x80 ";
        while (out.size() + unit.size() <= size) {
            out.append(unit);
        }
        while (out.size() < size) out.push_back('x');
    } else {
        out.assign(size, 'a');
        if (size >= 3) {
            out[size - 3] = static_cast<char>(0xF0);
            out[size - 2] = static_cast<char>(0x9F);
            out[size - 1] = static_cast<char>(0x98);
        } else if (size >= 1) {
            out[size - 1] = static_cast<char>(0xC3);
        }
    }
    return out;
}

struct bench1_row {
    std::size_t bytes = 0;
    std::string kind;
    int ops_per_repeat = 0;
    stats ns_per_op;
    double mib_per_s = 0.0;
    double allocs_per_op = 0.0;
    double alloc_bytes_per_op = 0.0;
};

std::vector<bench1_row> run_bench1(const cli_options& opts) {
    const std::vector<std::size_t> sizes{64, 4096, 262144};
    const std::vector<std::string> kinds{"ascii", "utf8", "invalid_tail"};
    std::vector<bench1_row> rows;

    for (const auto size : sizes) {
        for (const auto& kind : kinds) {
            const auto input = make_valid_text_input(size, kind);
            const std::string_view sv(input);
            const bool expected = (kind != "invalid_tail");
            if (synapse::detail::server_policy::valid_text(sv) != expected) {
                throw std::runtime_error("Bench 1 valid_text sanity check failed");
            }

            int ops = 200;
            if (size == 64) {
                ops = expected ? 20000 : 4000;
            } else if (size == 4096) {
                ops = expected ? 4000 : 1000;
            } else {
                ops = expected ? 200 : 100;
            }

            const int alloc_ops = 50;
            std::uint64_t total_allocs = 0;
            std::uint64_t total_alloc_bytes = 0;
            {
                alloc_scope guard;
                for (int i = 0; i < alloc_ops; ++i) {
                    const bool ok = synapse::detail::server_policy::valid_text(sv);
                    do_not_optimize(ok);
                }
                total_allocs = guard.count();
                total_alloc_bytes = guard.bytes();
            }

            for (int w = 0; w < opts.warmup; ++w) {
                for (int i = 0; i < ops / 4 + 1; ++i) {
                    const bool ok = synapse::detail::server_policy::valid_text(sv);
                    do_not_optimize(ok);
                }
            }

            std::vector<double> samples;
            samples.reserve(static_cast<std::size_t>(opts.repeats));
            for (int r = 0; r < opts.repeats; ++r) {
                const auto t0 = steady_clock::now();
                for (int i = 0; i < ops; ++i) {
                    const bool ok = synapse::detail::server_policy::valid_text(sv);
                    do_not_optimize(ok);
                }
                const auto t1 = steady_clock::now();
                samples.push_back(ns_since(t0, t1) / static_cast<double>(ops));
            }

            const auto s = summarize(std::move(samples));
            const double mib_per_s = (static_cast<double>(size) / (1024.0 * 1024.0)) / (s.median * 1.0e-9);
            rows.push_back(bench1_row{
                .bytes = size,
                .kind = kind,
                .ops_per_repeat = ops,
                .ns_per_op = s,
                .mib_per_s = mib_per_s,
                .allocs_per_op = static_cast<double>(total_allocs) / static_cast<double>(alloc_ops),
                .alloc_bytes_per_op = static_cast<double>(total_alloc_bytes) / static_cast<double>(alloc_ops),
            });
        }
    }
    return rows;
}

// ---------- Bench 2: compiled_schema::validate ----------

struct bench2_row {
    std::string case_name;
    int ops_per_repeat = 0;
    stats ops_per_s;
    double p50_us = 0.0;
    double p95_us = 0.0;
    double p99_us = 0.0;
};

json make_bench2_schema() {
    return json{
        {"$schema", "https://json-schema.org/draft/2020-12/schema"},
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"service", "version", "timestamp", "items", "meta"})},
        {"properties", {
            {"service", {
                {"type", "string"},
                {"pattern", "^[a-z][a-z0-9_.-]{2,31}$"}
            }},
            {"version", {
                {"type", "string"},
                {"pattern", "^[0-9]+\\.[0-9]+\\.[0-9]+$"}
            }},
            {"timestamp", {
                {"type", "string"},
                {"pattern", "^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z$"}
            }},
            {"meta", {
                {"type", "object"},
                {"additionalProperties", false},
                {"required", json::array({"region", "env", "tags"})},
                {"properties", {
                    {"region", {{"type", "string"}, {"enum", json::array({"us-east", "eu-west", "ap-south"})}}},
                    {"env", {{"type", "string"}, {"enum", json::array({"dev", "staging", "prod"})}}},
                    {"tags", {
                        {"type", "array"},
                        {"minItems", 1},
                        {"maxItems", 16},
                        {"items", {{"type", "string"}, {"pattern", "^[\\p{L}\\p{N}_-]+$"}}}
                    }}
                }}
            }},
            {"items", {
                {"type", "array"},
                {"minItems", 1},
                {"maxItems", 64},
                {"items", {
                    {"type", "object"},
                    {"additionalProperties", false},
                    {"required", json::array({"id", "code", "score", "enabled", "attrs"})},
                    {"properties", {
                        {"id", {{"type", "integer"}, {"minimum", 1}, {"maximum", 1000000}}},
                        {"code", {{"type", "string"}, {"pattern", "^[A-Z]{2,4}-[0-9]{4,8}$"}}},
                        {"score", {{"type", "number"}, {"minimum", 0.0}, {"maximum", 100.0}}},
                        {"enabled", {{"type", "boolean"}}},
                        {"attrs", {
                            {"type", "object"},
                            {"additionalProperties", false},
                            {"required", json::array({"owner", "weight"})},
                            {"properties", {
                                {"owner", {{"type", "string"}, {"minLength", 2}, {"maxLength", 40}}},
                                {"weight", {{"type", "number"}, {"minimum", 0.0}}}
                            }}
                        }}
                    }}
                }}
            }}
        }}
    };
}

json make_bench2_instance(bool valid) {
    json items = json::array();
    for (int i = 0; i < 16; ++i) {
        items.push_back(json{
            {"id", i + 1},
            {"code", "SYN-000123"},
            {"score", 42.5 + static_cast<double>(i)},
            {"enabled", (i % 2) == 0},
            {"attrs", {{"owner", "team-core"}, {"weight", 1.25 * static_cast<double>(i + 1)}}}
        });
    }
    if (!valid) {
        items.back()["code"] = "bad_code";
    }
    return json{
        {"service", "synapse-mcp.core"},
        {"version", "0.6.0"},
        {"timestamp", "2027-01-01T12:00:00Z"},
        {"meta", {
            {"region", "us-east"},
            {"env", "prod"},
            {"tags", json::array({"mcp", "cpp23", "perf", "caf\xC3\xA9"})}
        }},
        {"items", std::move(items)}
    };
}

std::vector<bench2_row> run_bench2(const cli_options& opts) {
    const auto compiled = synapse::detail::compile_schema(make_bench2_schema(), {});
    if (!compiled) {
        throw std::runtime_error("Bench 2 compile_schema failed: " + compiled.error().message);
    }

    const std::vector<std::pair<std::string, json>> cases{
        {"nested_valid", make_bench2_instance(true)},
        {"nested_invalid_tail", make_bench2_instance(false)},
    };
    std::vector<bench2_row> rows;
    constexpr int ops = 1000;

    for (const auto& [name, instance] : cases) {
        const bool expect_ok = (name == "nested_valid");
        if (compiled->validate(instance).has_value() != expect_ok) {
            throw std::runtime_error("Bench 2 schema validation sanity check failed for " + name);
        }

        for (int w = 0; w < opts.warmup; ++w) {
            for (int i = 0; i < 100; ++i) {
                const auto res = compiled->validate(instance);
                do_not_optimize(res.has_value());
            }
        }

        std::vector<double> throughput;
        std::vector<double> all_lat_us;
        throughput.reserve(static_cast<std::size_t>(opts.repeats));
        all_lat_us.reserve(static_cast<std::size_t>(opts.repeats * ops));
        std::vector<double> lat_us(static_cast<std::size_t>(ops));

        for (int r = 0; r < opts.repeats; ++r) {
            const auto batch_t0 = steady_clock::now();
            for (int i = 0; i < ops; ++i) {
                const auto t0 = steady_clock::now();
                const auto res = compiled->validate(instance);
                const auto t1 = steady_clock::now();
                do_not_optimize(res.has_value());
                lat_us[static_cast<std::size_t>(i)] = ns_since(t0, t1) * 1.0e-3;
            }
            const auto batch_t1 = steady_clock::now();
            const double sec = ns_since(batch_t0, batch_t1) * 1.0e-9;
            throughput.push_back(static_cast<double>(ops) / sec);
            all_lat_us.insert(all_lat_us.end(), lat_us.begin(), lat_us.end());
        }

        rows.push_back(bench2_row{
            .case_name = name,
            .ops_per_repeat = ops,
            .ops_per_s = summarize(std::move(throughput)),
            .p50_us = percentile(all_lat_us, 0.50),
            .p95_us = percentile(all_lat_us, 0.95),
            .p99_us = percentile(std::move(all_lat_us), 0.99),
        });
    }
    return rows;
}

// ---------- POSIX pipe harness for Bench 3 & Bench 4 ----------

#if defined(__unix__) || defined(__APPLE__)
bool write_all(int fd, std::string_view data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::write(fd, data.data() + sent, data.size() - sent);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

struct pipe_session {
    int c2s[2]{-1, -1};
    int s2c[2]{-1, -1};
    std::string read_buf;

    std::unique_ptr<synapse::stdio_transport> transport;
    std::unique_ptr<synapse::server> srv;

    pipe_session(const pipe_session&) = delete;
    pipe_session& operator=(const pipe_session&) = delete;

    explicit pipe_session(std::size_t payload_bytes, bool register_echo = true) {
        if (::pipe(c2s) != 0) throw std::runtime_error("pipe(c2s) failed");
        if (::pipe(s2c) != 0) {
            ::close(c2s[0]);
            ::close(c2s[1]);
            throw std::runtime_error("pipe(s2c) failed");
        }

        synapse::stdio_options t_opts;
        t_opts.max_frame_bytes = 1'048'576;
        t_opts.max_outbound_bytes = 4'194'304;
        transport = std::make_unique<synapse::stdio_transport>(c2s[0], s2c[1], t_opts);

        synapse::server_options s_opts;
        s_opts.max_pending_requests = 64;
        s_opts.tool_burst = 100000;
        s_opts.tool_requests_per_second = 100000.0;
        srv = std::make_unique<synapse::server>(
            *transport, synapse::server_info{.name = "synapse-bench", .version = "0.6.0"}, s_opts);

        if (register_echo) {
            std::string payload(payload_bytes, 'p');
            auto reg = srv->register_tool(
                synapse::tool{
                    .name = "echo_payload",
                    .description = "Returns fixed payload bytes",
                    .inputSchema = {{"type", "object"}}
                },
                [payload = std::move(payload)](const json&, const synapse::request_context&)
                    -> std::expected<synapse::tool_result, synapse::handler_error> {
                    return synapse::tool_result::from_text(payload);
                });
            if (!reg) throw std::runtime_error("register_tool failed: " + reg.error().message);
        }

        if (auto started = srv->start(); !started) {
            throw std::runtime_error("server::start failed: " + started.error().message);
        }

        // Complete MCP handshake.
        send_line(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"bench","version":"1.0"}}})" "\n");
        const auto init_resp = read_line();
        if (init_resp.find("\"result\"") == std::string::npos) {
            throw std::runtime_error("initialize failed: " + init_resp);
        }
        send_line(R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n");
    }

    ~pipe_session() {
        if (c2s[1] >= 0) { ::close(c2s[1]); c2s[1] = -1; }
        if (srv) { srv->stop(); (void)srv->wait(); }
        if (c2s[0] >= 0) { ::close(c2s[0]); c2s[0] = -1; }
        if (s2c[0] >= 0) { ::close(s2c[0]); s2c[0] = -1; }
        if (s2c[1] >= 0) { ::close(s2c[1]); s2c[1] = -1; }
    }

    void send_line(std::string_view line) {
        if (!write_all(c2s[1], line)) throw std::runtime_error("write_all failed");
    }

    std::string read_line() {
        for (;;) {
            if (const auto pos = read_buf.find('\n'); pos != std::string::npos) {
                std::string line = read_buf.substr(0, pos);
                read_buf.erase(0, pos + 1);
                return line;
            }
            char chunk[65536];
            const ssize_t n = ::read(s2c[0], chunk, sizeof(chunk));
            if (n > 0) {
                read_buf.append(chunk, static_cast<std::size_t>(n));
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                throw std::runtime_error("read_line EOF or error");
            }
        }
    }
};

struct bench3_row {
    std::string case_name;
    std::size_t payload_bytes = 0;
    int reqs_per_repeat = 0;
    stats ops_per_s;
    double p50_us = 0.0;
    double p99_us = 0.0;
    std::uint64_t vm_rss_before_kib = 0;
    std::uint64_t vm_rss_after_kib = 0;
    std::uint64_t vm_hwm_kib = 0;
    std::uint64_t ru_maxrss_kib = 0;
};

bench3_row run_bench3_case(const cli_options& opts, std::string_view name, std::size_t payload_bytes, int reqs) {
    const auto mem_before = read_memory();
    pipe_session session(payload_bytes, true);

    std::int64_t next_id = 1;
    auto do_rpc = [&]() -> double {
        const auto id = next_id++;
        const std::string req =
            R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
            R"(,"method":"tools/call","params":{"name":"echo_payload","arguments":{}}})" "\n";
        const auto t0 = steady_clock::now();
        session.send_line(req);
        const auto resp = session.read_line();
        const auto t1 = steady_clock::now();
        if (resp.size() < payload_bytes || resp.find("\"isError\":true") != std::string::npos) {
            throw std::runtime_error("Bench 3 unexpected RPC response size=" + std::to_string(resp.size()));
        }
        do_not_optimize(resp.size());
        return ns_since(t0, t1) * 1.0e-3;
    };

    const int warmup_reqs = opts.warmup > 0 ? (std::max)(1, reqs / 10) : 0;
    for (int i = 0; i < warmup_reqs; ++i) (void)do_rpc();

    std::vector<double> throughput;
    std::vector<double> all_lat_us;
    throughput.reserve(static_cast<std::size_t>(opts.repeats));
    all_lat_us.reserve(static_cast<std::size_t>(opts.repeats * reqs));

    for (int r = 0; r < opts.repeats; ++r) {
        const auto batch_t0 = steady_clock::now();
        for (int i = 0; i < reqs; ++i) {
            all_lat_us.push_back(do_rpc());
        }
        const auto batch_t1 = steady_clock::now();
        const double sec = ns_since(batch_t0, batch_t1) * 1.0e-9;
        throughput.push_back(static_cast<double>(reqs) / sec);
    }

    const auto mem_after = read_memory();
    return bench3_row{
        .case_name = std::string(name),
        .payload_bytes = payload_bytes,
        .reqs_per_repeat = reqs,
        .ops_per_s = summarize(std::move(throughput)),
        .p50_us = percentile(all_lat_us, 0.50),
        .p99_us = percentile(std::move(all_lat_us), 0.99),
        .vm_rss_before_kib = mem_before.vm_rss_kib,
        .vm_rss_after_kib = mem_after.vm_rss_kib,
        .vm_hwm_kib = mem_after.vm_hwm_kib,
        .ru_maxrss_kib = mem_after.ru_maxrss_kib,
    };
}

struct bench4_row {
    double wall_s = 0.0;
    double cpu_ms = 0.0;
    double cpu_pct = 0.0;
    std::uint64_t thread_count = 0;
    std::uint64_t bg_voluntary_switches = 0;
    std::uint64_t bg_nonvoluntary_switches = 0;
    double wakeup_hz = 0.0;
};

bench4_row run_bench4() {
    pipe_session session(0, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto sw0 = read_other_thread_switches();
    const double cpu0 = read_process_cpu_ms();
    const auto t0 = steady_clock::now();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    const auto t1 = steady_clock::now();
    const double cpu1 = read_process_cpu_ms();
    const auto sw1 = read_other_thread_switches();

    const double wall_s = ns_since(t0, t1) * 1.0e-9;
    const double cpu_ms = (std::max)(0.0, cpu1 - cpu0);
    const std::uint64_t vol = sw1.voluntary >= sw0.voluntary ? (sw1.voluntary - sw0.voluntary) : 0;
    const std::uint64_t nonvol = sw1.nonvoluntary >= sw0.nonvoluntary ? (sw1.nonvoluntary - sw0.nonvoluntary) : 0;
    return bench4_row{
        .wall_s = wall_s,
        .cpu_ms = cpu_ms,
        .cpu_pct = wall_s > 0.0 ? (cpu_ms / 1000.0 / wall_s * 100.0) : 0.0,
        .thread_count = sw1.thread_count,
        .bg_voluntary_switches = vol,
        .bg_nonvoluntary_switches = nonvol,
        .wakeup_hz = wall_s > 0.0 ? static_cast<double>(vol) / wall_s : 0.0,
    };
}
#endif

// ---------- Bench 5a: inflight_ lookup scaling on v0.6.0 API ----------

struct mock_transport {
    std::function<void(const json&)> on_message;
    std::function<void(synapse::close_reason)> on_close;
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> stopped{false};
    std::atomic<std::uint64_t> responses{0};

    std::size_t max_encoded_frame_bytes() const noexcept { return 1'048'576; }

    std::expected<void, synapse::sdk_error> start(
        decltype(on_message) msg_cb,
        decltype(on_close) close_cb = {}) {
        on_message = std::move(msg_cb);
        on_close = std::move(close_cb);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        if (wire.contains("id")) {
            std::lock_guard lock(mutex);
            responses.fetch_add(1, std::memory_order_relaxed);
            cv.notify_all();
        }
        return {};
    }

    void stop() noexcept {
        if (!stopped.exchange(true) && on_close) {
            on_close(synapse::close_reason::requested_stop);
        }
    }

    std::expected<void, synapse::sdk_error> wait() { return {}; }
    std::expected<bool, synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }

    bool wait_for_responses(std::uint64_t target, std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] {
            return responses.load(std::memory_order_relaxed) >= target;
        });
    }
};

struct bench5a_row {
    std::size_t inflight_depth = 0;
    int probes_per_repeat = 0;
    stats miss_cancel_ns;
    stats enqueue_tail_ns;
    stats cancel_tail_ns;
};

std::vector<bench5a_row> run_bench5a(const cli_options& opts) {
    const std::vector<std::size_t> depths{16, 256, 1024};
    constexpr int probes = 200;
    std::vector<bench5a_row> rows;

    for (const auto depth : depths) {
        mock_transport transport;
        synapse::server_options s_opts;
        s_opts.max_pending_requests = depth + 64;
        s_opts.tool_burst = 1'000'000;
        s_opts.tool_requests_per_second = 1'000'000.0;

        std::mutex gate_mu;
        std::condition_variable gate_cv;
        bool gate_entered = false;
        bool gate_open = false;

        synapse::server srv(transport, {.name = "bench5a", .version = "0.6.0"}, s_opts);
        auto reg_gate = srv.register_tool(
            synapse::tool{.name = "gate", .description = "blocks worker", .inputSchema = {{"type", "object"}}},
            [&](const json&, const synapse::request_context&)
                -> std::expected<synapse::tool_result, synapse::handler_error> {
                std::unique_lock lock(gate_mu);
                gate_entered = true;
                gate_cv.notify_all();
                gate_cv.wait(lock, [&] { return gate_open; });
                return synapse::tool_result::from_text("ok");
            });
        auto reg_noop = srv.register_tool(
            synapse::tool{.name = "noop", .description = "noop", .inputSchema = {{"type", "object"}}},
            [](const json&, const synapse::request_context&)
                -> std::expected<synapse::tool_result, synapse::handler_error> {
                return synapse::tool_result::from_text("ok");
            });
        if (!reg_gate || !reg_noop) throw std::runtime_error("Bench 5a register_tool failed");
        if (!srv.start()) throw std::runtime_error("Bench 5a server::start failed");

        transport.on_message(json{
            {"jsonrpc", "2.0"}, {"id", 0}, {"method", "initialize"},
            {"params", {{"protocolVersion", "2025-11-25"}, {"capabilities", json::object()},
                        {"clientInfo", {{"name", "bench"}, {"version", "1.0"}}}}}
        });
        if (!transport.wait_for_responses(1, std::chrono::seconds(5))) {
            throw std::runtime_error("Bench 5a initialize timeout");
        }
        transport.on_message(json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

        // Pin the sole worker inside "gate" (id = 1) so items 2..depth stay in inflight_.
        transport.on_message(json{
            {"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
            {"params", {{"name", "gate"}, {"arguments", json::object()}}}
        });
        {
            std::unique_lock lock(gate_mu);
            if (!gate_cv.wait_for(lock, std::chrono::seconds(5), [&] { return gate_entered; })) {
                throw std::runtime_error("Bench 5a gate entry timeout");
            }
        }
        for (std::size_t i = 2; i <= depth; ++i) {
            transport.on_message(json{
                {"jsonrpc", "2.0"}, {"id", static_cast<std::int64_t>(i)}, {"method", "tools/call"},
                {"params", {{"name", "noop"}, {"arguments", json::object()}}}
            });
        }

        const json miss_cancel = {
            {"jsonrpc", "2.0"},
            {"method", "notifications/cancelled"},
            {"params", {{"requestId", static_cast<std::int64_t>(999'999'999)}}}
        };

        std::int64_t probe_id = static_cast<std::int64_t>(depth + 100);
        auto make_probe_req = [&](std::int64_t id) {
            return json{
                {"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"},
                {"params", {{"name", "noop"}, {"arguments", json::object()}}}
            };
        };
        auto make_probe_cancel = [&](std::int64_t id) {
            return json{
                {"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
                {"params", {{"requestId", id}}}
            };
        };

        // Warmup.
        for (int w = 0; w < opts.warmup * 20; ++w) {
            transport.on_message(miss_cancel);
            const auto id = probe_id++;
            transport.on_message(make_probe_req(id));
            transport.on_message(make_probe_cancel(id));
        }

        std::vector<double> miss_samples;
        std::vector<double> enq_samples;
        std::vector<double> cancel_samples;
        miss_samples.reserve(static_cast<std::size_t>(opts.repeats));
        enq_samples.reserve(static_cast<std::size_t>(opts.repeats));
        cancel_samples.reserve(static_cast<std::size_t>(opts.repeats));

        for (int r = 0; r < opts.repeats; ++r) {
            const auto m0 = steady_clock::now();
            for (int i = 0; i < probes; ++i) {
                transport.on_message(miss_cancel);
            }
            const auto m1 = steady_clock::now();
            miss_samples.push_back(ns_since(m0, m1) / static_cast<double>(probes));

            double enq_total = 0.0;
            double cancel_total = 0.0;
            for (int i = 0; i < probes; ++i) {
                const auto id = probe_id++;
                const auto req = make_probe_req(id);
                const auto cancel = make_probe_cancel(id);
                const auto e0 = steady_clock::now();
                transport.on_message(req);
                const auto e1 = steady_clock::now();
                transport.on_message(cancel);
                const auto c1 = steady_clock::now();
                enq_total += ns_since(e0, e1);
                cancel_total += ns_since(e1, c1);
            }
            enq_samples.push_back(enq_total / static_cast<double>(probes));
            cancel_samples.push_back(cancel_total / static_cast<double>(probes));
        }

        // Release worker and drain all queued items before teardown.
        {
            std::lock_guard lock(gate_mu);
            gate_open = true;
            gate_cv.notify_all();
        }
        const auto expected_total = static_cast<std::uint64_t>(1 + depth);
        if (!transport.wait_for_responses(expected_total, std::chrono::seconds(15))) {
            throw std::runtime_error("Bench 5a drain timeout at P=" + std::to_string(depth));
        }
        srv.stop();
        (void)srv.wait();

        rows.push_back(bench5a_row{
            .inflight_depth = depth,
            .probes_per_repeat = probes,
            .miss_cancel_ns = summarize(std::move(miss_samples)),
            .enqueue_tail_ns = summarize(std::move(enq_samples)),
            .cancel_tail_ns = summarize(std::move(cancel_samples)),
        });
    }
    return rows;
}

#if defined(SYNAPSE_MCP_VERSION_MINOR) && SYNAPSE_MCP_VERSION_MINOR >= 7
struct noop_observer final : synapse::server_observer {};

struct bench5b_scaling_row {
    std::size_t workers = 0;
    int reqs_per_repeat = 0;
    stats ops_per_s;
    double speedup_vs_1 = 1.0;
};

struct bench5b_overhead_row {
    std::string label;
    std::size_t workers = 0;
    int reqs_per_repeat = 0;
    stats ns_per_req;
};

struct bench5b_result {
    std::vector<bench5b_scaling_row> scaling;
    std::vector<bench5b_overhead_row> overhead;
};

void burn_cpu_us(int microseconds) noexcept {
    const auto target = steady_clock::now() + std::chrono::microseconds(microseconds);
    std::uint64_t x = 0x9e3779b97f4a7c15ULL;
    while (steady_clock::now() < target) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        do_not_optimize(x);
    }
}

bench5b_result run_bench5b(const cli_options& opts) {
    bench5b_result out;
    constexpr int scaling_reqs = 800;
    double base_ops_s = 0.0;

    for (const std::size_t workers : {std::size_t{1}, std::size_t{4}, std::size_t{8}}) {
        std::vector<double> samples;
        samples.reserve(static_cast<std::size_t>(opts.repeats));
        for (int r = 0; r < opts.repeats; ++r) {
            mock_transport transport;
            auto pool = std::make_shared<synapse::thread_pool_executor>(workers, 1024);
            synapse::server_options s_opts;
            s_opts.max_pending_requests = 1024;
            s_opts.tool_burst = 1'000'000;
            s_opts.tool_requests_per_second = 1'000'000.0;
            s_opts.executor = pool;

            synapse::server srv(transport, {.name = "bench5b", .version = "0.7.0"}, s_opts);
            auto reg = srv.register_tool(
                synapse::tool{.name = "work", .description = "cpu work", .inputSchema = {{"type", "object"}}},
                [](const json&, const synapse::request_context&)
                    -> std::expected<synapse::tool_result, synapse::handler_error> {
                    burn_cpu_us(40);
                    return synapse::tool_result::from_text("ok");
                },
                synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent});
            if (!reg || !srv.start()) throw std::runtime_error("Bench 5b scaling setup failed");

            transport.on_message(json{
                {"jsonrpc", "2.0"}, {"id", 0}, {"method", "initialize"},
                {"params", {{"protocolVersion", "2025-11-25"}, {"capabilities", json::object()},
                            {"clientInfo", {{"name", "bench"}, {"version", "1.0"}}}}}
            });
            if (!transport.wait_for_responses(1, std::chrono::seconds(5))) {
                throw std::runtime_error("Bench 5b initialize timeout");
            }
            transport.on_message(json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

            const auto t0 = steady_clock::now();
            for (int i = 1; i <= scaling_reqs; ++i) {
                transport.on_message(json{
                    {"jsonrpc", "2.0"}, {"id", static_cast<std::int64_t>(i)},
                    {"method", "tools/call"},
                    {"params", {{"name", "work"}, {"arguments", json::object()}}}
                });
            }
            if (!transport.wait_for_responses(static_cast<std::uint64_t>(1 + scaling_reqs), std::chrono::seconds(30))) {
                throw std::runtime_error("Bench 5b scaling drain timeout");
            }
            const auto t1 = steady_clock::now();
            samples.push_back(static_cast<double>(scaling_reqs) / (ns_since(t0, t1) * 1.0e-9));
            srv.stop();
            (void)srv.wait();
        }
        const auto s = summarize(std::move(samples));
        if (workers == 1) base_ops_s = s.median;
        out.scaling.push_back(bench5b_scaling_row{
            .workers = workers,
            .reqs_per_repeat = scaling_reqs,
            .ops_per_s = s,
            .speedup_vs_1 = base_ops_s > 0.0 ? (s.median / base_ops_s) : 1.0,
        });
    }

    auto measure_overhead = [&](std::string label, std::size_t workers, bool with_obs, bool with_allow) {
        constexpr int oh_reqs = 2000;
        std::vector<double> samples;
        samples.reserve(static_cast<std::size_t>(opts.repeats));
        for (int r = 0; r < opts.repeats; ++r) {
            mock_transport transport;
            synapse::server_options s_opts;
            s_opts.max_pending_requests = 4096;
            s_opts.tool_burst = 1'000'000;
            s_opts.tool_requests_per_second = 1'000'000.0;
            s_opts.executor = std::make_shared<synapse::thread_pool_executor>(workers, 4096);
            if (with_obs) s_opts.observer = std::make_shared<noop_observer>();
            if (with_allow) {
                s_opts.allow_tool = [](std::string_view, const synapse::request_context&) { return true; };
            }

            synapse::server srv(transport, {.name = "bench5b-oh", .version = "0.7.0"}, s_opts);
            auto reg = srv.register_tool(
                synapse::tool{.name = "noop", .description = "noop", .inputSchema = {{"type", "object"}}},
                [](const json&, const synapse::request_context&)
                    -> std::expected<synapse::tool_result, synapse::handler_error> {
                    return synapse::tool_result::from_text("ok");
                },
                synapse::tool_policy{.concurrency = synapse::tool_concurrency::concurrent});
            if (!reg || !srv.start()) throw std::runtime_error("Bench 5b overhead setup failed");

            transport.on_message(json{
                {"jsonrpc", "2.0"}, {"id", 0}, {"method", "initialize"},
                {"params", {{"protocolVersion", "2025-11-25"}, {"capabilities", json::object()},
                            {"clientInfo", {{"name", "bench"}, {"version", "1.0"}}}}}
            });
            if (!transport.wait_for_responses(1, std::chrono::seconds(5))) {
                throw std::runtime_error("Bench 5b overhead initialize timeout");
            }
            transport.on_message(json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

            const auto t0 = steady_clock::now();
            for (int i = 1; i <= oh_reqs; ++i) {
                transport.on_message(json{
                    {"jsonrpc", "2.0"}, {"id", static_cast<std::int64_t>(i)},
                    {"method", "tools/call"},
                    {"params", {{"name", "noop"}, {"arguments", json::object()}}}
                });
            }
            if (!transport.wait_for_responses(static_cast<std::uint64_t>(1 + oh_reqs), std::chrono::seconds(30))) {
                throw std::runtime_error("Bench 5b overhead drain timeout");
            }
            const auto t1 = steady_clock::now();
            samples.push_back(ns_since(t0, t1) / static_cast<double>(oh_reqs));
            srv.stop();
            (void)srv.wait();
        }
        out.overhead.push_back(bench5b_overhead_row{
            .label = std::move(label),
            .workers = workers,
            .reqs_per_repeat = oh_reqs,
            .ns_per_req = summarize(std::move(samples)),
        });
    };

    measure_overhead("observer_null_allow_null", 1, false, false);
    measure_overhead("observer_noop_allow_null", 1, true, false);
    measure_overhead("observer_null_allow_mutex", 1, false, true);
    measure_overhead("observer_null_allow_null", 8, false, false);
    measure_overhead("observer_noop_allow_null", 8, true, false);
    measure_overhead("observer_null_allow_mutex", 8, false, true);
    return out;
}
#endif

} // namespace

int main(int argc, char** argv) {
    const auto opts = parse_cli(argc, argv);
    if (!opts) {
        std::cerr << "Invalid CLI arguments. Use --help for usage.\n";
        return 2;
    }

    try {
        std::vector<bench1_row> b1;
        std::vector<bench2_row> b2;
#if defined(__unix__) || defined(__APPLE__)
        std::vector<bench3_row> b3;
        std::optional<bench4_row> b4;
#endif
        std::vector<bench5a_row> b5a;
#if defined(SYNAPSE_MCP_VERSION_MINOR) && SYNAPSE_MCP_VERSION_MINOR >= 7
        std::optional<bench5b_result> b5b;
#endif

        if (want_bench(*opts, "bench1")) b1 = run_bench1(*opts);
        if (want_bench(*opts, "bench2")) b2 = run_bench2(*opts);
#if defined(__unix__) || defined(__APPLE__)
        if (want_bench(*opts, "bench3_128")) b3.push_back(run_bench3_case(*opts, "128B", 128, 1000));
        if (want_bench(*opts, "bench3_8k")) b3.push_back(run_bench3_case(*opts, "8KiB", 8192, 500));
        if (want_bench(*opts, "bench3_900k")) b3.push_back(run_bench3_case(*opts, "900KiB", 921600, 50));
        if (want_bench(*opts, "bench4")) b4 = run_bench4();
#endif
        if (want_bench(*opts, "bench5a")) b5a = run_bench5a(*opts);
#if defined(SYNAPSE_MCP_VERSION_MINOR) && SYNAPSE_MCP_VERSION_MINOR >= 7
        if (want_bench(*opts, "bench5b")) b5b = run_bench5b(*opts);
#endif

        if (opts->json_output) {
            json out{
                {"meta", {
                    {"synapse_mcp_version_minor", SYNAPSE_MCP_VERSION_MINOR},
                    {"repeats", opts->repeats},
                    {"warmup", opts->warmup},
                    {"bench", opts->bench},
#ifdef NDEBUG
                    {"ndebug", true},
#else
                    {"ndebug", false},
#endif
                }}
            };
            if (!b1.empty()) {
                json arr = json::array();
                for (const auto& r : b1) {
                    arr.push_back({
                        {"bytes", r.bytes}, {"kind", r.kind}, {"ops_per_repeat", r.ops_per_repeat},
                        {"ns_per_op_min", r.ns_per_op.min}, {"ns_per_op_median", r.ns_per_op.median},
                        {"ns_per_op_max", r.ns_per_op.max}, {"mib_per_s", r.mib_per_s},
                        {"allocs_per_op", r.allocs_per_op}, {"alloc_bytes_per_op", r.alloc_bytes_per_op}
                    });
                }
                out["bench1_valid_text"] = std::move(arr);
            }
            if (!b2.empty()) {
                json arr = json::array();
                for (const auto& r : b2) {
                    arr.push_back({
                        {"case", r.case_name}, {"ops_per_repeat", r.ops_per_repeat},
                        {"ops_per_s_min", r.ops_per_s.min}, {"ops_per_s_median", r.ops_per_s.median},
                        {"ops_per_s_max", r.ops_per_s.max},
                        {"p50_us", r.p50_us}, {"p95_us", r.p95_us}, {"p99_us", r.p99_us}
                    });
                }
                out["bench2_schema_validate"] = std::move(arr);
            }
#if defined(__unix__) || defined(__APPLE__)
            if (!b3.empty()) {
                json arr = json::array();
                for (const auto& r : b3) {
                    arr.push_back({
                        {"case", r.case_name}, {"payload_bytes", r.payload_bytes},
                        {"reqs_per_repeat", r.reqs_per_repeat},
                        {"ops_per_s_median", r.ops_per_s.median},
                        {"p50_us", r.p50_us}, {"p99_us", r.p99_us},
                        {"vm_rss_before_kib", r.vm_rss_before_kib},
                        {"vm_rss_after_kib", r.vm_rss_after_kib},
                        {"vm_hwm_kib", r.vm_hwm_kib},
                        {"ru_maxrss_kib", r.ru_maxrss_kib}
                    });
                }
                out["bench3_rpc_stdio"] = std::move(arr);
            }
            if (b4) {
                out["bench4_idle"] = {
                    {"wall_s", b4->wall_s}, {"cpu_ms", b4->cpu_ms}, {"cpu_pct", b4->cpu_pct},
                    {"thread_count", b4->thread_count},
                    {"bg_voluntary_switches", b4->bg_voluntary_switches},
                    {"bg_nonvoluntary_switches", b4->bg_nonvoluntary_switches},
                    {"wakeup_hz", b4->wakeup_hz}
                };
            }
#endif
            if (!b5a.empty()) {
                json arr = json::array();
                for (const auto& r : b5a) {
                    arr.push_back({
                        {"inflight_depth", r.inflight_depth}, {"probes_per_repeat", r.probes_per_repeat},
                        {"miss_cancel_ns_median", r.miss_cancel_ns.median},
                        {"miss_cancel_ns_min", r.miss_cancel_ns.min},
                        {"miss_cancel_ns_max", r.miss_cancel_ns.max},
                        {"enqueue_tail_ns_median", r.enqueue_tail_ns.median},
                        {"cancel_tail_ns_median", r.cancel_tail_ns.median}
                    });
                }
                out["bench5a_inflight_lookup"] = std::move(arr);
            }
#if defined(SYNAPSE_MCP_VERSION_MINOR) && SYNAPSE_MCP_VERSION_MINOR >= 7
            if (b5b) {
                json sc = json::array();
                for (const auto& r : b5b->scaling) {
                    sc.push_back({
                        {"workers", r.workers}, {"reqs_per_repeat", r.reqs_per_repeat},
                        {"ops_per_s_median", r.ops_per_s.median},
                        {"ops_per_s_min", r.ops_per_s.min}, {"ops_per_s_max", r.ops_per_s.max},
                        {"speedup_vs_1", r.speedup_vs_1}
                    });
                }
                json oh = json::array();
                for (const auto& r : b5b->overhead) {
                    oh.push_back({
                        {"label", r.label}, {"workers", r.workers}, {"reqs_per_repeat", r.reqs_per_repeat},
                        {"ns_per_req_median", r.ns_per_req.median},
                        {"ns_per_req_min", r.ns_per_req.min}, {"ns_per_req_max", r.ns_per_req.max}
                    });
                }
                out["bench5b_pool_and_hooks"] = {{"scaling", std::move(sc)}, {"overhead", std::move(oh)}};
            }
#endif
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        std::cout << std::fixed << std::setprecision(2);
        std::cout << "# Synapse MCP Benchmark (minor=" << SYNAPSE_MCP_VERSION_MINOR
                  << ", repeats=" << opts->repeats << ", warmup=" << opts->warmup << ")\n\n";

        if (!b1.empty()) {
            std::cout << "## Bench 1: `server_policy::valid_text`\n\n"
                      << "| Size (B) | Kind | Median ns/op | Min–Max ns/op | MiB/s | `operator new`/op | Alloc B/op |\n"
                      << "|---:|---|---:|---:|---:|---:|---:|\n";
            for (const auto& r : b1) {
                std::cout << "| " << r.bytes << " | " << r.kind << " | " << r.ns_per_op.median
                          << " | " << r.ns_per_op.min << "–" << r.ns_per_op.max
                          << " | " << r.mib_per_s << " | " << r.allocs_per_op
                          << " | " << r.alloc_bytes_per_op << " |\n";
            }
            std::cout << "\n";
        }

        if (!b2.empty()) {
            std::cout << "## Bench 2: `compiled_schema::validate`\n\n"
                      << "| Case | Median ops/s | Min–Max ops/s | p50 (µs) | p95 (µs) | p99 (µs) |\n"
                      << "|---|---:|---:|---:|---:|---:|\n";
            for (const auto& r : b2) {
                std::cout << "| " << r.case_name << " | " << r.ops_per_s.median
                          << " | " << r.ops_per_s.min << "–" << r.ops_per_s.max
                          << " | " << r.p50_us << " | " << r.p95_us << " | " << r.p99_us << " |\n";
            }
            std::cout << "\n";
        }

#if defined(__unix__) || defined(__APPLE__)
        if (!b3.empty()) {
            std::cout << "## Bench 3: End-to-End RPC over `stdio_transport` Pipes\n\n"
                      << "| Payload | Median ops/s | p50 (µs) | p99 (µs) | VmRSS before→after (KiB) | VmHWM (KiB) | ru_maxrss (KiB) |\n"
                      << "|---|---:|---:|---:|---:|---:|---:|\n";
            for (const auto& r : b3) {
                std::cout << "| " << r.case_name << " | " << r.ops_per_s.median
                          << " | " << r.p50_us << " | " << r.p99_us
                          << " | " << r.vm_rss_before_kib << "→" << r.vm_rss_after_kib
                          << " | " << r.vm_hwm_kib << " | " << r.ru_maxrss_kib << " |\n";
            }
            std::cout << "\n";
        }

        if (b4) {
            std::cout << "## Bench 4: Idle CPU & Wakeup Rate\n\n"
                      << "| Wall (s) | CPU (ms) | CPU (%) | Threads | BG vol switches | BG nonvol switches | Wakeup (Hz) |\n"
                      << "|---:|---:|---:|---:|---:|---:|---:|\n"
                      << "| " << b4->wall_s << " | " << b4->cpu_ms << " | " << b4->cpu_pct
                      << " | " << b4->thread_count << " | " << b4->bg_voluntary_switches
                      << " | " << b4->bg_nonvoluntary_switches << " | " << b4->wakeup_hz << " |\n\n";
        }
#endif

        if (!b5a.empty()) {
            std::cout << "## Bench 5a: `inflight_` Lookup Cost\n\n"
                      << "| Depth P | Miss cancel ns/op (med) | Enqueue tail ns/op (med) | Cancel tail ns/op (med) |\n"
                      << "|---:|---:|---:|---:|\n";
            for (const auto& r : b5a) {
                std::cout << "| " << r.inflight_depth << " | " << r.miss_cancel_ns.median
                          << " | " << r.enqueue_tail_ns.median
                          << " | " << r.cancel_tail_ns.median << " |\n";
            }
            std::cout << "\n";
        }

#if defined(SYNAPSE_MCP_VERSION_MINOR) && SYNAPSE_MCP_VERSION_MINOR >= 7
        if (b5b) {
            std::cout << "## Bench 5b: `thread_pool_executor` Scaling & Hook Overhead\n\n"
                      << "| Workers | Median ops/s | Min–Max ops/s | Speedup vs 1 |\n"
                      << "|---:|---:|---:|---:|\n";
            for (const auto& r : b5b->scaling) {
                std::cout << "| " << r.workers << " | " << r.ops_per_s.median
                          << " | " << r.ops_per_s.min << "–" << r.ops_per_s.max
                          << " | " << r.speedup_vs_1 << "x |\n";
            }
            std::cout << "\n| Case | Workers | Median ns/req | Min–Max ns/req |\n"
                      << "|---|---:|---:|---:|\n";
            for (const auto& r : b5b->overhead) {
                std::cout << "| " << r.label << " | " << r.workers
                          << " | " << r.ns_per_req.median
                          << " | " << r.ns_per_req.min << "–" << r.ns_per_req.max << " |\n";
            }
            std::cout << "\n";
        }
#endif

        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Benchmark error: " << ex.what() << '\n';
        return 1;
    }
}

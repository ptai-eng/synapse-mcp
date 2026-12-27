#include "native_status_state.hpp"
#include <cstddef>
#include <iostream>
#include <limits>
#include <optional>
#include <string_view>

namespace {

std::optional<std::optional<std::size_t>> parse_page_size_arg(int argc, char** argv) {
    if (argc == 1) {
        return std::optional<std::size_t>{std::nullopt};
    }
    if (argc != 2) {
        return std::nullopt;
    }
    constexpr std::string_view prefix = "--page-size=";
    const std::string_view arg(argv[1]);
    if (!arg.starts_with(prefix)) {
        return std::nullopt;
    }
    const std::string_view value = arg.substr(prefix.size());
    if (value.empty()) {
        return std::nullopt;
    }
    constexpr std::size_t max_val = (std::numeric_limits<std::size_t>::max)();
    std::size_t parsed = 0;
    for (const char ch : value) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::size_t>(ch - '0');
        if (parsed > (max_val - digit) / 10u) {
            return std::nullopt;
        }
        parsed = parsed * 10u + digit;
    }
    if (parsed < 1) {
        return std::nullopt;
    }
    return std::optional<std::size_t>{parsed};
}

} // namespace

int main(int argc, char** argv) {
    const auto page_size = parse_page_size_arg(argc, argv);
    if (!page_size) {
        std::cerr << "Invalid argument. Usage: native_status [--page-size=<positive-integer>]\n";
        return 1;
    }
    native_status_state state;
    synapse::stdio_transport transport;
    synapse::server server(
        transport,
        native_status_server_info(),
        native_status_server_options(*page_size));
    if (!register_native_status(server, state)) { std::cerr << "Cannot register application methods\n"; return 1; }
    if (!server.start()) { std::cerr << "Cannot start server\n"; return 1; }
    if (!server.wait()) { std::cerr << "Cannot join server\n"; return 1; }
    return 0;
}

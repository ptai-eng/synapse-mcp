#include <synapse/detail/base64.hpp>
#include <synapse/detail/pagination.hpp>
#include <synapse/server.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;

struct fake_transport {
    std::function<void(const json&)> message;
    std::function<void(synapse::close_reason)> closed;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<json> output;
    std::atomic<bool> stopped{false};

    std::expected<void, synapse::sdk_error> start(
        std::function<void(const json&)> on_message,
        std::function<void(synapse::close_reason)> on_closed) {
        message = std::move(on_message);
        closed = std::move(on_closed);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        std::lock_guard lock(mutex);
        output.push_back(wire);
        changed.notify_all();
        return {};
    }

    void stop() noexcept {
        if (!stopped.exchange(true) && closed) {
            closed(synapse::close_reason::requested_stop);
        }
    }

    std::expected<void, synapse::sdk_error> wait() { return {}; }

    std::expected<bool, synapse::sdk_error> wait_for(std::chrono::milliseconds) {
        return true;
    }

    json next() {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, std::chrono::seconds(3), [&] { return !output.empty(); })) {
            return nullptr;
        }
        auto wire = std::move(output.front());
        output.erase(output.begin());
        return wire;
    }

    json request(int id, const char* method, json params = json::object()) {
        message({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}});
        return next();
    }

    json initialize_session() {
        auto reply = request(
            0,
            "initialize",
            {{"protocolVersion", "2025-11-25"},
             {"capabilities", json::object()},
             {"clientInfo", {{"name", "pagination-test"}, {"version", "1.0.0"}}}});
        REQUIRE(reply.is_object());
        REQUIRE(reply.contains("result"));
        message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        return reply;
    }
};

struct list_method_spec {
    const char* rpc_method;
    const char* array_field;
    const char* key_field;
    synapse::detail::list_method enum_tag;
};

constexpr std::array<list_method_spec, 4> k_all_methods{{
    {"tools/list", "tools", "name", synapse::detail::list_method::tools},
    {"resources/list", "resources", "uri", synapse::detail::list_method::resources},
    {"resources/templates/list", "resourceTemplates", "uriTemplate", synapse::detail::list_method::resource_templates},
    {"prompts/list", "prompts", "name", synapse::detail::list_method::prompts},
}};

void register_five_of_each(synapse::server& server) {
    // Register in deliberately non-sorted order to prove lexicographical ordering across pages.
    const std::array<const char*, 5> keys{"e", "b", "d", "a", "c"};
    for (const char* k : keys) {
        const std::string suffix(k);
        REQUIRE(server.register_tool(
            synapse::tool{
                .name = "tool_" + suffix,
                .description = "Tool " + suffix,
                .inputSchema = {{"type", "object"}},
            },
            [](const json&, const synapse::request_context&)
                -> std::expected<synapse::tool_result, synapse::handler_error> {
                return synapse::tool_result::from_text("ok");
            }));

        REQUIRE(server.register_resource(
            synapse::resource{
                .uri = "app://res/" + suffix,
                .name = "Res " + suffix,
                .description = "Resource " + suffix,
            },
            [](const synapse::request_context&)
                -> std::expected<synapse::resource_result, synapse::handler_error> {
                return synapse::resource_result::from_text("ok");
            }));

        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://tpl/" + suffix + "/{id}",
                .name = "Tpl " + suffix,
                .description = "Template " + suffix,
            },
            [](const std::string&,
               const std::map<std::string, std::string>&,
               const synapse::request_context&)
                -> std::expected<synapse::resource_result, synapse::handler_error> {
                return synapse::resource_result::from_text("ok");
            }));

        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "prompt_" + suffix,
                .description = "Prompt " + suffix,
            },
            [](const std::map<std::string, std::string>&, const synapse::request_context&)
                -> std::expected<synapse::prompt_result, synapse::handler_error> {
                return synapse::prompt_result{.messages = {synapse::prompt_message::user_text("ok")}};
            }));
    }
}

std::vector<std::string> expected_sorted_keys(synapse::detail::list_method method) {
    switch (method) {
        case synapse::detail::list_method::tools:
            return {"tool_a", "tool_b", "tool_c", "tool_d", "tool_e"};
        case synapse::detail::list_method::resources:
            return {"app://res/a", "app://res/b", "app://res/c", "app://res/d", "app://res/e"};
        case synapse::detail::list_method::resource_templates:
            return {"app://tpl/a/{id}",
                    "app://tpl/b/{id}",
                    "app://tpl/c/{id}",
                    "app://tpl/d/{id}",
                    "app://tpl/e/{id}"};
        case synapse::detail::list_method::prompts:
            return {"prompt_a", "prompt_b", "prompt_c", "prompt_d", "prompt_e"};
    }
    return {};
}

std::string craft_cursor_with_valid_crc(std::uint8_t magic0,
                                        std::uint8_t magic1,
                                        std::uint8_t version,
                                        std::uint8_t method_tag,
                                        std::uint64_t generation,
                                        std::uint64_t offset) {
    std::array<std::byte, synapse::detail::cursor_raw_bytes> raw{};
    raw[0] = static_cast<std::byte>(magic0);
    raw[1] = static_cast<std::byte>(magic1);
    raw[2] = static_cast<std::byte>(version);
    raw[3] = static_cast<std::byte>(method_tag);
    synapse::detail::pagination_internal::write_be64(
        std::span<std::byte, 8>(raw.data() + 4, 8), generation);
    synapse::detail::pagination_internal::write_be64(
        std::span<std::byte, 8>(raw.data() + 12, 8), offset);
    const std::uint32_t crc =
        synapse::detail::crc32_ieee(std::span<const std::byte>(raw.data(), 20));
    synapse::detail::pagination_internal::write_be32(
        std::span<std::byte, 4>(raw.data() + 20, 4), crc);
    return synapse::detail::encode_base64url_nopad(raw);
}

char flip_base64url_char(char ch) noexcept {
    return (ch == 'A') ? 'B' : 'A';
}

} // namespace

TEST_CASE("v050.pagination.disabled_default_and_invalid_page_size", "[v050][pagination]") {
    // 1. Default list_page_size == std::nullopt returns full sorted lists with no nextCursor and rejects any cursor.
    {
        fake_transport transport;
        synapse::server server(transport);
        register_five_of_each(server);
        REQUIRE(server.start());
        (void)transport.initialize_session();

        int id = 1;
        for (const auto& spec : k_all_methods) {
            INFO("Unpaginated method=" << spec.rpc_method);
            const auto full = transport.request(id++, spec.rpc_method);
            REQUIRE(full.contains("result"));
            CHECK_FALSE(full["result"].contains("nextCursor"));
            const auto& arr = full["result"][spec.array_field];
            REQUIRE(arr.size() == 5);
            std::vector<std::string> got;
            for (const auto& item : arr) {
                got.push_back(item[spec.key_field].get<std::string>());
            }
            CHECK(got == expected_sorted_keys(spec.enum_tag));

            const auto valid_token = synapse::detail::encode_cursor(spec.enum_tag, 2, 0);
            REQUIRE(valid_token.has_value());
            for (const std::string& cursor : {std::string{}, std::string{"arbitrary"}, *valid_token}) {
                const auto rejected =
                    transport.request(id++, spec.rpc_method, {{"cursor", cursor}});
                REQUIRE(rejected.contains("error"));
                CHECK(rejected["error"]["code"] == -32602);
            }
        }

        server.stop();
        REQUIRE(server.wait());
    }

    // 2. list_page_size == 0 is rejected at start() with sdk_errc::invalid_state.
    {
        fake_transport transport;
        synapse::server_options options;
        options.list_page_size = 0;
        synapse::server server(transport, {}, options);
        const auto started = server.start();
        REQUIRE_FALSE(started.has_value());
        CHECK(started.error().code == synapse::sdk_errc::invalid_state);
    }
}

TEST_CASE("v050.pagination.cursor_chain_sizes_and_idempotency", "[v050][pagination]") {
    // 1. list_page_size = 2 over 5 items: pages of 2, 2, 1 + idempotency on all 4 methods.
    {
        fake_transport transport;
        synapse::server_options options;
        options.list_page_size = 2;
        synapse::server server(transport, {}, options);
        register_five_of_each(server);
        REQUIRE(server.start());
        (void)transport.initialize_session();

        int id = 1;
        for (const auto& spec : k_all_methods) {
            INFO("page_size=2 method=" << spec.rpc_method);
            const auto p1 = transport.request(id++, spec.rpc_method);
            REQUIRE(p1.contains("result"));
            REQUIRE(p1["result"][spec.array_field].size() == 2);
            REQUIRE(p1["result"].contains("nextCursor"));
            const std::string c1 = p1["result"]["nextCursor"].get<std::string>();
            CHECK(c1.size() == synapse::detail::cursor_encoded_chars);

            const auto p2 = transport.request(id++, spec.rpc_method, {{"cursor", c1}});
            REQUIRE(p2.contains("result"));
            REQUIRE(p2["result"][spec.array_field].size() == 2);
            REQUIRE(p2["result"].contains("nextCursor"));
            const std::string c2 = p2["result"]["nextCursor"].get<std::string>();
            CHECK(c2 != c1);

            const auto p3 = transport.request(id++, spec.rpc_method, {{"cursor", c2}});
            REQUIRE(p3.contains("result"));
            REQUIRE(p3["result"][spec.array_field].size() == 1);
            CHECK_FALSE(p3["result"].contains("nextCursor"));

            // Idempotency: re-requesting page 2 and page 3 with same cursors returns identical slices.
            const auto p2_repeat = transport.request(id++, spec.rpc_method, {{"cursor", c1}});
            CHECK(p2_repeat["result"] == p2["result"]);
            const auto p3_repeat = transport.request(id++, spec.rpc_method, {{"cursor", c2}});
            CHECK(p3_repeat["result"] == p3["result"]);

            // Combined keys across the 3 pages match exact lexicographical order.
            std::vector<std::string> combined;
            for (const auto& page : {p1, p2, p3}) {
                for (const auto& item : page["result"][spec.array_field]) {
                    combined.push_back(item[spec.key_field].get<std::string>());
                }
            }
            CHECK(combined == expected_sorted_keys(spec.enum_tag));
        }

        server.stop();
        REQUIRE(server.wait());
    }

    // 2. list_page_size = 1 over 5 items: pages of 1, 1, 1, 1, 1 on all 4 methods.
    {
        fake_transport transport;
        synapse::server_options options;
        options.list_page_size = 1;
        synapse::server server(transport, {}, options);
        register_five_of_each(server);
        REQUIRE(server.start());
        (void)transport.initialize_session();

        int id = 1;
        for (const auto& spec : k_all_methods) {
            INFO("page_size=1 method=" << spec.rpc_method);
            std::vector<std::string> collected;
            std::optional<std::string> cursor;
            for (int page = 0; page < 5; ++page) {
                const json params =
                    cursor.has_value() ? json{{"cursor", *cursor}} : json::object();
                const auto reply = transport.request(id++, spec.rpc_method, params);
                REQUIRE(reply.contains("result"));
                REQUIRE(reply["result"][spec.array_field].size() == 1);
                collected.push_back(
                    reply["result"][spec.array_field][0][spec.key_field].get<std::string>());
                if (page < 4) {
                    REQUIRE(reply["result"].contains("nextCursor"));
                    cursor = reply["result"]["nextCursor"].get<std::string>();
                } else {
                    CHECK_FALSE(reply["result"].contains("nextCursor"));
                    cursor.reset();
                }
            }
            CHECK(collected == expected_sorted_keys(spec.enum_tag));
        }

        server.stop();
        REQUIRE(server.wait());
    }

    // 3. list_page_size == total (5) and list_page_size > total (10): single page, no nextCursor.
    for (const std::size_t page_size : {std::size_t{5}, std::size_t{10}}) {
        fake_transport transport;
        synapse::server_options options;
        options.list_page_size = page_size;
        synapse::server server(transport, {}, options);
        register_five_of_each(server);
        REQUIRE(server.start());
        (void)transport.initialize_session();

        int id = 1;
        for (const auto& spec : k_all_methods) {
            INFO("page_size=" << page_size << " method=" << spec.rpc_method);
            const auto reply = transport.request(id++, spec.rpc_method);
            REQUIRE(reply.contains("result"));
            CHECK_FALSE(reply["result"].contains("nextCursor"));
            REQUIRE(reply["result"][spec.array_field].size() == 5);
            std::vector<std::string> got;
            for (const auto& item : reply["result"][spec.array_field]) {
                got.push_back(item[spec.key_field].get<std::string>());
            }
            CHECK(got == expected_sorted_keys(spec.enum_tag));
        }

        server.stop();
        REQUIRE(server.wait());
    }

    // 4. Empty list with list_page_size = 2: returns empty array, no nextCursor, rejects any cursor.
    {
        fake_transport transport;
        synapse::server_options options;
        options.list_page_size = 2;
        synapse::server server(transport, {}, options);
        REQUIRE(server.start());
        (void)transport.initialize_session();

        int id = 1;
        for (const auto& spec : k_all_methods) {
            INFO("empty list method=" << spec.rpc_method);
            const auto reply = transport.request(id++, spec.rpc_method);
            REQUIRE(reply.contains("result"));
            CHECK(reply["result"][spec.array_field] == json::array());
            CHECK_FALSE(reply["result"].contains("nextCursor"));

            const auto crafted_offset_1 = synapse::detail::encode_cursor(spec.enum_tag, 1, 0);
            REQUIRE(crafted_offset_1.has_value());
            for (const std::string& cursor : {std::string{}, std::string{"invalid"}, *crafted_offset_1}) {
                const auto rejected =
                    transport.request(id++, spec.rpc_method, {{"cursor", cursor}});
                REQUIRE(rejected.contains("error"));
                CHECK(rejected["error"]["code"] == -32602);
            }
        }

        server.stop();
        REQUIRE(server.wait());
    }
}

TEST_CASE("v050.pagination.negative_cursor_controls_all_methods", "[v050][pagination]") {
    fake_transport transport;
    synapse::server_options options;
    options.list_page_size = 2;
    synapse::server server(transport, {}, options);
    register_five_of_each(server);
    REQUIRE(server.start());
    (void)transport.initialize_session();

    // Capture a legitimate page-1 nextCursor for each of the 4 list methods.
    std::array<std::string, 4> valid_cursors{};
    int id = 1;
    for (std::size_t i = 0; i < k_all_methods.size(); ++i) {
        const auto p1 = transport.request(id++, k_all_methods[i].rpc_method);
        REQUIRE(p1.contains("result"));
        REQUIRE(p1["result"].contains("nextCursor"));
        valid_cursors[i] = p1["result"]["nextCursor"].get<std::string>();
        REQUIRE(valid_cursors[i].size() == synapse::detail::cursor_encoded_chars);
    }

    // 1. Cross-method cursors (all 12 cross-method pairs must return -32602).
    for (std::size_t target = 0; target < k_all_methods.size(); ++target) {
        for (std::size_t source = 0; source < k_all_methods.size(); ++source) {
            if (target == source) {
                continue;
            }
            INFO("source=" << k_all_methods[source].rpc_method
                           << " target=" << k_all_methods[target].rpc_method);
            const auto reply = transport.request(
                id++, k_all_methods[target].rpc_method, {{"cursor", valid_cursors[source]}});
            REQUIRE(reply.contains("error"));
            CHECK(reply["error"]["code"] == -32602);
        }
    }

    // 2. Per-method negative controls: bit flips, malformed encodings, non-string types, and valid-CRC forged payloads.
    for (std::size_t i = 0; i < k_all_methods.size(); ++i) {
        const auto& spec = k_all_methods[i];
        const std::string& good = valid_cursors[i];
        const auto method_byte = static_cast<std::uint8_t>(spec.enum_tag);

        std::string flip_head = good;
        flip_head[0] = flip_base64url_char(flip_head[0]);

        std::string flip_mid = good;
        flip_mid[16] = flip_base64url_char(flip_mid[16]);

        std::string flip_crc = good;
        flip_crc[31] = flip_base64url_char(flip_crc[31]);

        std::string with_pad_1 = good.substr(0, 31) + "=";
        std::string with_pad_2 = good.substr(0, 30) + "==";
        std::string std_b64_plus = good;
        std_b64_plus[10] = '+';
        std::string std_b64_slash = good;
        std_b64_slash[10] = '/';
        std::string bad_char = good;
        bad_char[5] = '!';

        const std::vector<std::string> bad_string_cursors = {
            flip_head,
            flip_mid,
            flip_crc,
            "",
            good.substr(0, 31),
            good + "A",
            with_pad_1,
            with_pad_2,
            std_b64_plus,
            std_b64_slash,
            bad_char,
            // Manually crafted cursors with VALID IEEE CRC32:
            craft_cursor_with_valid_crc(0x53u, 0x43u, 1u, method_byte, 1u, 2u), // generation = 1
            craft_cursor_with_valid_crc(0x53u, 0x43u, 1u, method_byte, 0u, 0u), // offset = 0
            craft_cursor_with_valid_crc(0x53u, 0x43u, 1u, method_byte, 0u, 5u), // offset == total_items
            craft_cursor_with_valid_crc(0x53u, 0x43u, 1u, method_byte, 0u, 6u), // offset > total_items
            craft_cursor_with_valid_crc(
                0x53u,
                0x43u,
                1u,
                method_byte,
                0u,
                (std::numeric_limits<std::uint64_t>::max)()), // huge offset
            craft_cursor_with_valid_crc(0x58u, 0x43u, 1u, method_byte, 0u, 2u), // wrong magic
            craft_cursor_with_valid_crc(0x53u, 0x43u, 0u, method_byte, 0u, 2u), // wrong version 0
            craft_cursor_with_valid_crc(0x53u, 0x43u, 2u, method_byte, 0u, 2u), // wrong version 2
            craft_cursor_with_valid_crc(0x53u, 0x43u, 1u, 0u, 0u, 2u),          // invalid method tag 0
            craft_cursor_with_valid_crc(0x53u, 0x43u, 1u, 5u, 0u, 2u),          // invalid method tag 5
        };

        for (const auto& bad : bad_string_cursors) {
            INFO("method=" << spec.rpc_method << " bad_cursor=" << bad);
            const auto reply = transport.request(id++, spec.rpc_method, {{"cursor", bad}});
            REQUIRE(reply.contains("error"));
            CHECK(reply["error"]["code"] == -32602);
        }

        // Non-string cursor values.
        const std::vector<json> non_string_cursors = {
            json(123),
            json(nullptr),
            json::object(),
            json::array(),
            json(true),
            json(1.5),
        };
        for (const auto& bad : non_string_cursors) {
            INFO("method=" << spec.rpc_method << " non_string_cursor=" << bad.dump());
            const auto reply = transport.request(id++, spec.rpc_method, {{"cursor", bad}});
            REQUIRE(reply.contains("error"));
            CHECK(reply["error"]["code"] == -32602);
        }

        // Non-object params: array hits list_page (-32602), primitive hits JSON-RPC decoder (-32600).
        const auto array_params_reply = transport.request(id++, spec.rpc_method, json::array());
        REQUIRE(array_params_reply.contains("error"));
        CHECK(array_params_reply["error"]["code"] == -32602);

        const auto scalar_params_reply = transport.request(id++, spec.rpc_method, json(42));
        REQUIRE(scalar_params_reply.contains("error"));
        CHECK(scalar_params_reply["error"]["code"] == -32600);
    }

    server.stop();
    REQUIRE(server.wait());
}

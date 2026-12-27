#include <synapse/detail/base64.hpp>
#include <synapse/server.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using json = nlohmann::json;

struct fake_transport {
    std::function<void(const json&)> message;
    std::function<void(synapse::close_reason)> closed;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<json> output;
    std::vector<json> notifications;
    std::atomic<bool> stopped{false};
    std::atomic<std::size_t> frame_capacity{1'048'576};

    std::size_t max_encoded_frame_bytes() const noexcept {
        return frame_capacity.load();
    }

    std::expected<void, synapse::sdk_error> start(
        std::function<void(const json&)> on_message,
        std::function<void(synapse::close_reason)> on_closed) {
        message = std::move(on_message);
        closed = std::move(on_closed);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        std::lock_guard lock(mutex);
        if (!wire.contains("id") && wire.contains("method")) {
            notifications.push_back(wire);
        } else {
            output.push_back(wire);
        }
        changed.notify_all();
        return {};
    }

    std::vector<json> drain_notifications() {
        std::lock_guard lock(mutex);
        std::vector<json> drained;
        drained.swap(notifications);
        return drained;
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
             {"clientInfo", {{"name", "rich-surface-test"}, {"version", "1.0.0"}}}});
        REQUIRE(reply.is_object());
        REQUIRE(reply.contains("result"));
        message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        return reply;
    }
};

std::vector<std::byte> make_bytes(std::initializer_list<unsigned int> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const unsigned int v : values) {
        out.push_back(static_cast<std::byte>(v & 0xFFu));
    }
    return out;
}

std::vector<std::byte> make_pattern_bytes(std::size_t count, unsigned int seed = 0x13u) {
    std::vector<std::byte> out;
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        out.push_back(static_cast<std::byte>((i * 37u + seed) & 0xFFu));
    }
    return out;
}

std::string make_png_data_uri(std::size_t raw_byte_count) {
    const auto bytes = make_pattern_bytes(raw_byte_count, 0x89u);
    return "data:image/png;base64," + synapse::detail::encode_base64(bytes);
}

synapse::tool make_simple_tool(std::string name, std::optional<synapse::schema> output_schema = std::nullopt) {
    synapse::tool desc{};
    desc.name = std::move(name);
    desc.description = "Test tool";
    desc.inputSchema = {{"type", "object"}};
    desc.outputSchema = std::move(output_schema);
    return desc;
}

} // namespace

TEST_CASE("v050.rich_surface.output_schema_catalog_and_registration", "[v050][rich_surface]") {
    fake_transport transport;
    std::atomic<int> mode{0};
    synapse::server server(transport);

    auto handler = [&](const json&, const synapse::request_context&)
        -> std::expected<synapse::tool_result, synapse::handler_error> {
        if (mode.load() == 0) {
            return synapse::tool_result::from_structured(
                {{"metric", {{"score", 88}, {"label", "healthy"}}}});
        }
        if (mode.load() == 1) {
            return synapse::tool_result::from_structured(
                {{"metric", {{"score", 101}, {"label", "out-of-range"}}}});
        }
        return synapse::tool_result::from_structured(
            {{"metric", {{"score", "string-after-mutation"}, {"label", "bad"}}}});
    };

    // Compile outputSchema against a scoped catalog, then mutate and destroy the catalog.
    {
        synapse::schema_catalog catalog;
        catalog.emplace(
            "urn:synapse:test:metric",
            json{
                {"$id", "urn:synapse:test:metric"},
                {"type", "object"},
                {"properties",
                 {{"score", {{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}},
                  {"label", {{"type", "string"}}}}},
                {"required", {"score", "label"}},
                {"additionalProperties", false},
            });

        auto metric_tool = make_simple_tool(
            "check_metric",
            json{
                {"type", "object"},
                {"properties", {{"metric", {{"$ref", "urn:synapse:test:metric"}}}}},
                {"required", {"metric"}},
                {"additionalProperties", false},
            });

        const auto reg = server.register_tool(metric_tool, handler, catalog);
        REQUIRE(reg.has_value());

        // Mutate caller catalog to contradict original schema, then destroy it on scope exit.
        catalog["urn:synapse:test:metric"]["properties"]["score"] = {{"type", "string"}};
        catalog.clear();
    }

    // Invalid outputSchema forms must return sdk_errc::invalid_schema and leave registry untouched.
    const std::vector<std::pair<std::string, json>> bad_schemas = {
        {"bad_not_object_arr", json::array()},
        {"bad_not_object_int", 42},
        {"bad_not_object_str", "object"},
        {"bad_missing_type", json::object()},
        {"bad_type_array", {{"type", "array"}}},
        {"bad_type_string", {{"type", "string"}}},
        {"bad_props_not_object", {{"type", "object"}, {"properties", json::array()}}},
        {"bad_syntax_required", {{"type", "object"}, {"required", 7}}},
        {"bad_syntax_minprops", {{"type", "object"}, {"minProperties", -1}}},
        {"bad_unresolved_ref",
         {{"type", "object"},
          {"properties", {{"x", {{"$ref", "urn:synapse:test:does_not_exist"}}}}}}},
    };

    for (const auto& [name, bad_schema] : bad_schemas) {
        INFO("Rejected outputSchema case: " << name);
        const auto res = server.register_tool(make_simple_tool(name, bad_schema), handler);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == synapse::sdk_errc::invalid_schema);
    }

    // Reusing one of the rejected names with a valid schema must succeed (nothing leaked into registry).
    REQUIRE(server.register_tool(
        make_simple_tool("bad_missing_type", json{{"type", "object"}}),
        [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_structured({{"ok", true}});
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    // Only check_metric and the validly re-registered bad_missing_type are listed.
    const auto list = transport.request(1, "tools/list");
    REQUIRE(list.contains("result"));
    REQUIRE(list["result"]["tools"].size() == 2);
    CHECK(list["result"]["tools"][0]["name"] == "bad_missing_type");
    CHECK(list["result"]["tools"][1]["name"] == "check_metric");

    // Rejected tool names remain unknown.
    const auto unknown = transport.request(2, "tools/call", {{"name", "bad_unresolved_ref"}});
    REQUIRE(unknown.contains("error"));
    CHECK(unknown["error"]["code"] == -32602);

    // Valid structuredContent matches compiled snapshot even after catalog destruction.
    mode = 0;
    const auto ok_reply = transport.request(3, "tools/call", {{"name", "check_metric"}});
    REQUIRE(ok_reply.contains("result"));
    CHECK_FALSE(ok_reply["result"].contains("isError"));
    const json expected_payload = {{"metric", {{"score", 88}, {"label", "healthy"}}}};
    CHECK(ok_reply["result"]["structuredContent"] == expected_payload);
    REQUIRE(ok_reply["result"]["content"].size() == 1);
    CHECK(ok_reply["result"]["content"][0]["type"] == "text");
    CHECK(ok_reply["result"]["content"][0]["text"] == expected_payload.dump());

    // Original integer upper-bound constraint is still enforced.
    mode = 1;
    const auto oob_reply = transport.request(4, "tools/call", {{"name", "check_metric"}});
    REQUIRE(oob_reply.contains("result"));
    CHECK(oob_reply["result"]["isError"] == true);
    CHECK_FALSE(oob_reply["result"].contains("structuredContent"));
    CHECK(oob_reply["result"]["content"] ==
          json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
    CHECK(oob_reply.dump().find("out-of-range") == std::string::npos);

    // String value that would only match the mutated catalog is rejected by compiled snapshot.
    mode = 2;
    const auto mutated_reply = transport.request(5, "tools/call", {{"name", "check_metric"}});
    REQUIRE(mutated_reply.contains("result"));
    CHECK(mutated_reply["result"]["isError"] == true);
    CHECK_FALSE(mutated_reply["result"].contains("structuredContent"));
    CHECK(mutated_reply["result"]["content"] ==
          json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
    CHECK(mutated_reply.dump().find("string-after-mutation") == std::string::npos);

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v050.rich_surface.structured_content_lifecycle_and_gates", "[v050][rich_surface]") {
    fake_transport transport;
    synapse::server server(transport);

    const json strict_output_schema = {
        {"type", "object"},
        {"properties",
         {{"status", {{"type", "string"}}},
          {"count", {{"type", "integer"}}}}},
        {"required", {"status", "count"}},
        {"additionalProperties", false},
    };

    REQUIRE(server.register_tool(
        make_simple_tool("typed_tool", strict_output_schema),
        [](const json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const auto mode = args.value("mode", std::string{"explicit"});
            if (mode == "explicit") {
                return synapse::tool_result::from_structured(
                    {{"status", "ok"}, {"count", 3}},
                    {synapse::text_content{"Summary: 3 items"}});
            }
            if (mode == "fallback") {
                return synapse::tool_result::from_structured({{"status", "ok"}, {"count", 7}});
            }
            if (mode == "missing_structured") {
                return synapse::tool_result::from_text("SECRET_PLAIN_ONLY");
            }
            if (mode == "schema_violation") {
                return synapse::tool_result::from_structured(
                    {{"status", "SECRET_LEAK"}, {"count", "not-an-int"}});
            }
            if (mode == "extra_field") {
                return synapse::tool_result::from_structured(
                    {{"status", "ok"}, {"count", 1}, {"extra", "SECRET_EXTRA"}});
            }
            return std::unexpected(synapse::handler_error{"Domain error message"});
        }));

    REQUIRE(server.register_tool(
        make_simple_tool("untyped_tool", std::nullopt),
        [](const json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const auto kind = args.value("kind", std::string{"object"});
            if (kind == "object") {
                return synapse::tool_result::from_structured({{"k", "v"}});
            }
            if (kind == "array") {
                return synapse::tool_result::from_structured(json::array({1, 2, 3}));
            }
            if (kind == "string") {
                return synapse::tool_result::from_structured(json("SECRET_SCALAR"));
            }
            if (kind == "int") {
                return synapse::tool_result::from_structured(json(99));
            }
            if (kind == "bool") {
                return synapse::tool_result::from_structured(json(true));
            }
            return synapse::tool_result::from_structured(json(nullptr));
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    // Explicit content + valid structuredContent.
    const auto explicit_reply = transport.request(
        1, "tools/call", {{"name", "typed_tool"}, {"arguments", {{"mode", "explicit"}}}});
    REQUIRE(explicit_reply.contains("result"));
    CHECK_FALSE(explicit_reply["result"].contains("isError"));
    CHECK(explicit_reply["result"]["structuredContent"] == json{{"status", "ok"}, {"count", 3}});
    CHECK(explicit_reply["result"]["content"] ==
          json::array({{{"type", "text"}, {"text", "Summary: 3 items"}}}));

    // Empty content auto-synthesizes fallback TextContent equal to serialized JSON.
    const auto fallback_reply = transport.request(
        2, "tools/call", {{"name", "typed_tool"}, {"arguments", {{"mode", "fallback"}}}});
    REQUIRE(fallback_reply.contains("result"));
    CHECK_FALSE(fallback_reply["result"].contains("isError"));
    const json expected_fallback = {{"status", "ok"}, {"count", 7}};
    CHECK(fallback_reply["result"]["structuredContent"] == expected_fallback);
    REQUIRE(fallback_reply["result"]["content"].size() == 1);
    CHECK(fallback_reply["result"]["content"][0] ==
          json{{"type", "text"}, {"text", expected_fallback.dump()}});

    // Missing structuredContent or schema violations fail closed with sanitized error and no structuredContent.
    int id = 10;
    for (const char* bad_mode : {"missing_structured", "schema_violation", "extra_field"}) {
        INFO("bad_mode=" << bad_mode);
        const auto bad_reply = transport.request(
            id++, "tools/call", {{"name", "typed_tool"}, {"arguments", {{"mode", bad_mode}}}});
        REQUIRE(bad_reply.contains("result"));
        CHECK_FALSE(bad_reply.contains("error"));
        CHECK(bad_reply["result"]["isError"] == true);
        CHECK_FALSE(bad_reply["result"].contains("structuredContent"));
        CHECK(bad_reply["result"]["content"] ==
              json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
        CHECK(bad_reply.dump().find("SECRET_") == std::string::npos);
    }

    // handler_error bypasses outputSchema and omits structuredContent.
    const auto domain_err = transport.request(
        20, "tools/call", {{"name", "typed_tool"}, {"arguments", {{"mode", "domain_error"}}}});
    REQUIRE(domain_err.contains("result"));
    CHECK(domain_err["result"]["isError"] == true);
    CHECK_FALSE(domain_err["result"].contains("structuredContent"));
    CHECK(domain_err["result"]["content"] ==
          json::array({{{"type", "text"}, {"text", "Domain error message"}}}));

    // Tool without outputSchema accepts object structuredContent...
    const auto untyped_ok = transport.request(
        30, "tools/call", {{"name", "untyped_tool"}, {"arguments", {{"kind", "object"}}}});
    REQUIRE(untyped_ok.contains("result"));
    CHECK_FALSE(untyped_ok["result"].contains("isError"));
    CHECK(untyped_ok["result"]["structuredContent"] == json{{"k", "v"}});

    // ...and fails closed on every non-object structuredContent even without outputSchema.
    for (const char* bad_kind : {"array", "string", "int", "bool", "null"}) {
        INFO("untyped non-object kind=" << bad_kind);
        const auto bad_reply = transport.request(
            id++, "tools/call", {{"name", "untyped_tool"}, {"arguments", {{"kind", bad_kind}}}});
        REQUIRE(bad_reply.contains("result"));
        CHECK(bad_reply["result"]["isError"] == true);
        CHECK_FALSE(bad_reply["result"].contains("structuredContent"));
        CHECK(bad_reply["result"]["content"] ==
              json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
        CHECK(bad_reply.dump().find("SECRET_") == std::string::npos);
    }

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v050.rich_surface.structured_content_filter_output_anti_bypass", "[v050][rich_surface]") {
    fake_transport transport;
    std::atomic<int> filter_calls{0};
    std::atomic<bool> op_always_tools_call{true};

    synapse::server_options options;
    options.filter_output = [&](std::string_view op,
                                std::string_view text,
                                const synapse::request_context&)
        -> std::expected<std::string, synapse::handler_error> {
        ++filter_calls;
        if (op != "tools/call") {
            op_always_tools_call = false;
        }
        if (text.find("TOP_SECRET_REJECT") != std::string_view::npos) {
            return std::unexpected(synapse::handler_error{"private filter rejection"});
        }
        if (text.find("BREAK_JSON_TOKEN") != std::string_view::npos) {
            return std::string("{not valid json");
        }
        if (text.find("BREAK_ARRAY_TOKEN") != std::string_view::npos) {
            return std::string("[1,2,3]");
        }
        std::string out(text);
        const std::string needle_ok = "SECRET_OK";
        for (std::size_t pos = out.find(needle_ok); pos != std::string::npos;
             pos = out.find(needle_ok, pos)) {
            out.replace(pos, needle_ok.size(), "CLEAN");
        }
        const std::string needle_long = "SHORT";
        for (std::size_t pos = out.find(needle_long); pos != std::string::npos;
             pos = out.find(needle_long, pos)) {
            out.replace(pos, needle_long.size(), "REDACTED_EXCEEDS_MAXLEN");
        }
        return out;
    };

    synapse::server server(transport, {}, options);

    const json schema_maxlen = {
        {"type", "object"},
        {"properties",
         {{"nested",
           {{"type", "object"},
            {"properties", {{"note", {{"type", "string"}, {"maxLength", 12}}}}},
            {"required", {"note"}},
            {"additionalProperties", false}}}}},
        {"required", {"nested"}},
        {"additionalProperties", false},
    };

    auto emit_case = [](const json& args, const synapse::request_context&)
        -> std::expected<synapse::tool_result, synapse::handler_error> {
        const auto kind = args.value("kind", std::string{});
        if (kind == "ctrl_val") {
            return synapse::tool_result::from_structured(
                {{"nested", {{"note", std::string("LEAK\x1b" "x")}}}});
        }
        if (kind == "del_val") {
            return synapse::tool_result::from_structured(
                {{"nested", {{"note", std::string("LEAK\x7f" "x")}}}});
        }
        if (kind == "ctrl_key") {
            json obj = json::object();
            obj[std::string("bad\x07key")] = "LEAK_KEY_VAL";
            return synapse::tool_result::from_structured({{"nested", std::move(obj)}});
        }
        if (kind == "bad_utf8_val") {
            return synapse::tool_result::from_structured(
                {{"nested", {{"note", std::string("\xff\xfe", 2)}}}});
        }
        if (kind == "bad_utf8_key") {
            json obj = json::object();
            obj[std::string("\xc0\xaf", 2)] = "LEAK_UTF8_KEY";
            return synapse::tool_result::from_structured({{"nested", std::move(obj)}});
        }
        if (kind == "filter_reject") {
            return synapse::tool_result::from_structured(
                {{"nested", {{"note", "TOP_SECRET_REJECT"}}}});
        }
        if (kind == "redact_ok") {
            return synapse::tool_result::from_structured(
                {{"nested", {{"note", "v:SECRET_OK"}}}});
        }
        if (kind == "redact_breaks_schema") {
            return synapse::tool_result::from_structured(
                {{"nested", {{"note", "SHORT"}}}});
        }
        if (kind == "redact_breaks_json") {
            return synapse::tool_result::from_structured(
                {{"nested", {{"note", "BREAK_JSON_TOKEN"}}}});
        }
        return synapse::tool_result::from_structured(
            {{"nested", {{"note", "BREAK_ARRAY_TOKEN"}}}});
    };

    REQUIRE(server.register_tool(make_simple_tool("guarded", schema_maxlen), emit_case));
    REQUIRE(server.register_tool(make_simple_tool("untyped_guarded", std::nullopt), emit_case));
    REQUIRE(server.start());
    (void)transport.initialize_session();

    // (a) Control chars & invalid UTF-8 inside nested keys/values rejected both with and without outputSchema.
    int id = 1;
    for (const char* tool_name : {"guarded", "untyped_guarded"}) {
        for (const char* kind : {"ctrl_val", "del_val", "ctrl_key", "bad_utf8_val", "bad_utf8_key"}) {
            INFO(tool_name << ":" << kind);
            const auto reply = transport.request(
                id++, "tools/call", {{"name", tool_name}, {"arguments", {{"kind", kind}}}});
            REQUIRE(reply.contains("result"));
            CHECK(reply["result"]["isError"] == true);
            CHECK_FALSE(reply["result"].contains("structuredContent"));
            CHECK(reply["result"]["content"] ==
                  json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
            CHECK(reply.dump().find("LEAK") == std::string::npos);
        }
    }

    // (b) Custom filter_output rejecting secret inside structuredContent fails closed with no leak.
    for (const char* tool_name : {"guarded", "untyped_guarded"}) {
        const auto reply = transport.request(
            id++, "tools/call", {{"name", tool_name}, {"arguments", {{"kind", "filter_reject"}}}});
        REQUIRE(reply.contains("result"));
        CHECK(reply["result"]["isError"] == true);
        CHECK_FALSE(reply["result"].contains("structuredContent"));
        CHECK(reply["result"]["content"] ==
              json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
        const std::string dumped = reply.dump();
        CHECK(dumped.find("TOP_SECRET_REJECT") == std::string::npos);
        CHECK(dumped.find("private filter") == std::string::npos);
    }

    // (c1) Redaction updates BOTH structuredContent AND synthesized fallback content[0].text.
    const auto redacted = transport.request(
        id++, "tools/call", {{"name", "guarded"}, {"arguments", {{"kind", "redact_ok"}}}});
    REQUIRE(redacted.contains("result"));
    CHECK_FALSE(redacted["result"].contains("isError"));
    const json expected_redacted = {{"nested", {{"note", "v:CLEAN"}}}};
    CHECK(redacted["result"]["structuredContent"] == expected_redacted);
    REQUIRE(redacted["result"]["content"].size() == 1);
    CHECK(redacted["result"]["content"][0]["type"] == "text");
    const std::string fallback_text = redacted["result"]["content"][0]["text"].get<std::string>();
    CHECK(json::parse(fallback_text) == expected_redacted);
    CHECK(redacted.dump().find("SECRET_OK") == std::string::npos);

    // (c2) Redaction that violates outputSchema (maxLength exceeded) fails closed.
    const auto schema_broken = transport.request(
        id++, "tools/call", {{"name", "guarded"}, {"arguments", {{"kind", "redact_breaks_schema"}}}});
    REQUIRE(schema_broken.contains("result"));
    CHECK(schema_broken["result"]["isError"] == true);
    CHECK_FALSE(schema_broken["result"].contains("structuredContent"));
    CHECK(schema_broken["result"]["content"] ==
          json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
    CHECK(schema_broken.dump().find("REDACTED_EXCEEDS_MAXLEN") == std::string::npos);
    CHECK(schema_broken.dump().find("SHORT") == std::string::npos);

    // (c3) Redaction producing invalid JSON or non-object JSON fails closed even without outputSchema.
    for (const char* kind : {"redact_breaks_json", "redact_breaks_array"}) {
        const auto broken = transport.request(
            id++, "tools/call", {{"name", "untyped_guarded"}, {"arguments", {{"kind", kind}}}});
        REQUIRE(broken.contains("result"));
        CHECK(broken["result"]["isError"] == true);
        CHECK_FALSE(broken["result"].contains("structuredContent"));
        CHECK(broken["result"]["content"] ==
              json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));
    }

    CHECK(filter_calls.load() > 0);
    CHECK(op_always_tools_call.load());

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v050.rich_surface.all_five_content_blocks_tools_and_prompts", "[v050][rich_surface]") {
    fake_transport transport;
    synapse::server server(transport);

    const std::vector<std::byte> png_bytes =
        make_bytes({0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0xFF, 0x7F, 0x42});
    const std::vector<std::byte> wav_bytes =
        make_bytes({0x52, 0x49, 0x46, 0x46, 0x24, 0x00, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45, 0xFE});
    const std::vector<std::byte> blob_bytes =
        make_bytes({0x00, 0x01, 0x02, 0x7E, 0x80, 0xFE, 0xFF});

    const synapse::content_annotations ann_full{
        .audience = {synapse::role::user, synapse::role::assistant},
        .priority = 0.75,
        .lastModified = "2026-01-15T10:30:00Z",
    };
    const synapse::content_annotations ann_zero{
        .audience = {synapse::role::assistant},
        .priority = 0.0,
        .lastModified = "2024-02-29T23:59:59.500+02:00",
    };
    const synapse::content_annotations ann_one{
        .audience = {synapse::role::user},
        .priority = 1.0,
        .lastModified = std::nullopt,
    };

    const synapse::icon link_icon{
        .src = "https://example.org/icons/doc.png",
        .mimeType = "image/png",
        .sizes = {"48x48", "any"},
        .theme = synapse::icon_theme::dark,
    };

    auto build_all_blocks = [&]() -> std::vector<synapse::content_block> {
        return {
            synapse::text_content{.text = "Hello rich block", .annotations = ann_full},
            synapse::image_content{.data = png_bytes, .mimeType = "image/png", .annotations = ann_zero},
            synapse::audio_content{.data = wav_bytes, .mimeType = "audio/wav", .annotations = ann_one},
            synapse::resource_link{
                .uri = "app://docs/guide",
                .name = "guide",
                .title = "User Guide",
                .description = "Complete guide",
                .mimeType = "text/markdown",
                .size = 4096,
                .annotations = ann_full,
                .icons = {link_icon},
            },
            synapse::resource_link{
                .uri = "app://docs/minimal",
                .name = "minimal",
            },
            synapse::embedded_resource{
                .resource = synapse::resource_contents::from_text(
                    "app://notes/1", "Embedded text payload", "text/plain"),
                .annotations = ann_one,
            },
            synapse::embedded_resource{
                .resource = synapse::resource_contents::from_blob(
                    "app://blobs/1", blob_bytes, "application/octet-stream"),
                .annotations = std::nullopt,
            },
        };
    };

    auto make_bad_block = [&](const std::string& kind) -> synapse::content_block {
        if (kind == "image_audio_mime") {
            return synapse::image_content{.data = png_bytes, .mimeType = "audio/mpeg"};
        }
        if (kind == "image_text_mime") {
            return synapse::image_content{.data = png_bytes, .mimeType = "text/plain"};
        }
        if (kind == "audio_image_mime") {
            return synapse::audio_content{.data = wav_bytes, .mimeType = "image/png"};
        }
        if (kind == "priority_neg") {
            return synapse::text_content{
                .text = "bad",
                .annotations = synapse::content_annotations{.priority = -0.1},
            };
        }
        if (kind == "priority_gt_one") {
            return synapse::text_content{
                .text = "bad",
                .annotations = synapse::content_annotations{.priority = 1.1},
            };
        }
        if (kind == "priority_nan") {
            return synapse::text_content{
                .text = "bad",
                .annotations = synapse::content_annotations{
                    .priority = std::numeric_limits<double>::quiet_NaN()},
            };
        }
        if (kind == "priority_inf") {
            return synapse::text_content{
                .text = "bad",
                .annotations = synapse::content_annotations{
                    .priority = std::numeric_limits<double>::infinity()},
            };
        }
        if (kind == "bad_last_modified_text") {
            return synapse::text_content{
                .text = "bad",
                .annotations = synapse::content_annotations{.lastModified = "not-a-timestamp"},
            };
        }
        if (kind == "bad_last_modified_leap") {
            return synapse::text_content{
                .text = "bad",
                .annotations = synapse::content_annotations{.lastModified = "2025-02-29T00:00:00Z"},
            };
        }
        if (kind == "link_bad_uri") {
            return synapse::resource_link{.uri = "relative/no-scheme", .name = "bad"};
        }
        if (kind == "link_js_icon") {
            return synapse::resource_link{
                .uri = "app://docs/ok",
                .name = "bad",
                .icons = {synapse::icon{.src = "javascript:alert(1)"}},
            };
        }
        if (kind == "embedded_empty_uri") {
            return synapse::embedded_resource{
                .resource = synapse::resource_contents::from_text("", "body", "text/plain"),
            };
        }
        return synapse::embedded_resource{
            .resource = synapse::resource_contents::from_text("bad uri with space", "body", "text/plain"),
        };
    };

    REQUIRE(server.register_tool(
        make_simple_tool("rich_blocks"),
        [&](const json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            const auto kind = args.value("kind", std::string{"all"});
            if (kind == "all") {
                return synapse::tool_result{.content = build_all_blocks()};
            }
            return synapse::tool_result{.content = {make_bad_block(kind)}};
        }));

    synapse::prompt rich_prompt{};
    rich_prompt.name = "rich_prompt";
    rich_prompt.description = "Prompt returning all rich blocks";
    rich_prompt.arguments = {
        synapse::prompt_argument{.name = "kind", .description = "Block kind", .required = false}};

    REQUIRE(server.register_prompt(
        rich_prompt,
        [&](const std::map<std::string, std::string>& args, const synapse::request_context&)
            -> std::expected<synapse::prompt_result, synapse::handler_error> {
            const auto it = args.find("kind");
            const std::string kind = (it != args.end()) ? it->second : "all";
            if (kind == "all") {
                synapse::prompt_result res{};
                res.description = "Rich prompt output";
                auto blocks = build_all_blocks();
                for (std::size_t i = 0; i < blocks.size(); ++i) {
                    res.messages.push_back(synapse::prompt_message{
                        .role = (i % 2 == 0) ? synapse::prompt_role::user : synapse::prompt_role::assistant,
                        .content = std::move(blocks[i]),
                    });
                }
                return res;
            }
            return synapse::prompt_result{
                .messages = {synapse::prompt_message{
                    .role = synapse::prompt_role::user,
                    .content = make_bad_block(kind),
                }},
            };
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    auto verify_blocks = [&](const std::vector<json>& blocks) {
        REQUIRE(blocks.size() == 7);

        // 0: text_content
        CHECK(blocks[0] == json{
            {"type", "text"},
            {"text", "Hello rich block"},
            {"annotations",
             {{"audience", {"user", "assistant"}},
              {"priority", 0.75},
              {"lastModified", "2026-01-15T10:30:00Z"}}},
        });

        // 1: image_content
        CHECK(blocks[1]["type"] == "image");
        CHECK(blocks[1]["mimeType"] == "image/png");
        CHECK(blocks[1]["annotations"] == json{
            {"audience", {"assistant"}},
            {"priority", 0.0},
            {"lastModified", "2024-02-29T23:59:59.500+02:00"},
        });
        const auto decoded_png = synapse::from_base64(blocks[1]["data"].get<std::string>());
        REQUIRE(decoded_png.has_value());
        CHECK(*decoded_png == png_bytes);

        // 2: audio_content
        CHECK(blocks[2]["type"] == "audio");
        CHECK(blocks[2]["mimeType"] == "audio/wav");
        CHECK(blocks[2]["annotations"] == json{{"audience", {"user"}}, {"priority", 1.0}});
        const auto decoded_wav = synapse::from_base64(blocks[2]["data"].get<std::string>());
        REQUIRE(decoded_wav.has_value());
        CHECK(*decoded_wav == wav_bytes);

        // 3: full resource_link
        CHECK(blocks[3] == json{
            {"type", "resource_link"},
            {"uri", "app://docs/guide"},
            {"name", "guide"},
            {"title", "User Guide"},
            {"description", "Complete guide"},
            {"mimeType", "text/markdown"},
            {"size", 4096},
            {"annotations",
             {{"audience", {"user", "assistant"}},
              {"priority", 0.75},
              {"lastModified", "2026-01-15T10:30:00Z"}}},
            {"icons",
             json::array({{{"src", "https://example.org/icons/doc.png"},
                           {"mimeType", "image/png"},
                           {"sizes", {"48x48", "any"}},
                           {"theme", "dark"}}})},
        });

        // 4: minimal resource_link omits optional fields
        CHECK(blocks[4] == json{
            {"type", "resource_link"},
            {"uri", "app://docs/minimal"},
            {"name", "minimal"},
        });

        // 5: embedded_resource text variant
        CHECK(blocks[5] == json{
            {"type", "resource"},
            {"resource",
             {{"uri", "app://notes/1"},
              {"text", "Embedded text payload"},
              {"mimeType", "text/plain"}}},
            {"annotations", {{"audience", {"user"}}, {"priority", 1.0}}},
        });

        // 6: embedded_resource blob variant
        CHECK(blocks[6]["type"] == "resource");
        CHECK_FALSE(blocks[6].contains("annotations"));
        CHECK(blocks[6]["resource"]["uri"] == "app://blobs/1");
        CHECK(blocks[6]["resource"]["mimeType"] == "application/octet-stream");
        CHECK_FALSE(blocks[6]["resource"].contains("text"));
        const auto decoded_blob =
            synapse::from_base64(blocks[6]["resource"]["blob"].get<std::string>());
        REQUIRE(decoded_blob.has_value());
        CHECK(*decoded_blob == blob_bytes);
    };

    // Verify on tools/call.
    const auto tool_reply = transport.request(1, "tools/call", {{"name", "rich_blocks"}});
    REQUIRE(tool_reply.contains("result"));
    CHECK_FALSE(tool_reply["result"].contains("isError"));
    std::vector<json> tool_blocks;
    for (const auto& item : tool_reply["result"]["content"]) {
        tool_blocks.push_back(item);
    }
    verify_blocks(tool_blocks);

    // Verify on prompts/get.
    const auto prompt_reply = transport.request(2, "prompts/get", {{"name", "rich_prompt"}});
    REQUIRE(prompt_reply.contains("result"));
    CHECK(prompt_reply["result"]["description"] == "Rich prompt output");
    REQUIRE(prompt_reply["result"]["messages"].size() == 7);
    std::vector<json> prompt_blocks;
    for (std::size_t i = 0; i < prompt_reply["result"]["messages"].size(); ++i) {
        const auto& msg = prompt_reply["result"]["messages"][i];
        CHECK(msg["role"] == ((i % 2 == 0) ? "user" : "assistant"));
        prompt_blocks.push_back(msg["content"]);
    }
    verify_blocks(prompt_blocks);

    // Negative controls on BOTH tools/call (isError: true) and prompts/get (-32603).
    const std::vector<std::string> negative_kinds = {
        "image_audio_mime",
        "image_text_mime",
        "audio_image_mime",
        "priority_neg",
        "priority_gt_one",
        "priority_nan",
        "priority_inf",
        "bad_last_modified_text",
        "bad_last_modified_leap",
        "link_bad_uri",
        "link_js_icon",
        "embedded_empty_uri",
        "embedded_bad_uri",
    };

    int id = 100;
    for (const auto& kind : negative_kinds) {
        INFO("Negative content block kind: " << kind);

        const auto bad_tool = transport.request(
            id++, "tools/call", {{"name", "rich_blocks"}, {"arguments", {{"kind", kind}}}});
        REQUIRE(bad_tool.contains("result"));
        CHECK(bad_tool["result"]["isError"] == true);
        CHECK(bad_tool["result"]["content"] ==
              json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));

        const auto bad_prompt = transport.request(
            id++, "prompts/get", {{"name", "rich_prompt"}, {"arguments", {{"kind", kind}}}});
        REQUIRE(bad_prompt.contains("error"));
        CHECK(bad_prompt["error"]["code"] == -32603);
    }

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v050.rich_surface.binary_resources_and_size_gates", "[v050][rich_surface]") {
    constexpr std::size_t k_max_binary = 64;
    const auto exact_bytes = make_pattern_bytes(k_max_binary, 0x21u);
    const auto over_bytes = make_pattern_bytes(k_max_binary + 1, 0x21u);

    fake_transport transport;
    synapse::server_options options;
    options.max_binary_content_bytes = k_max_binary;
    synapse::server server(transport, {}, options);

    // Multi-content resource returning text (inherited uri/mime), blob (custom uri/mime), and text (custom).
    REQUIRE(server.register_resource(
        synapse::resource{
            .uri = "app://bundle",
            .name = "Bundle",
            .description = "Mixed text and binary",
            .mimeType = "text/plain",
        },
        [&](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result{
                .contents = {
                    synapse::resource_contents::from_text("", "Inherited URI and MIME"),
                    synapse::resource_contents::from_blob(
                        "app://bundle/part.bin", exact_bytes, "application/octet-stream"),
                    synapse::resource_contents::from_text(
                        "app://bundle/notes.md", "# Notes", "text/markdown"),
                },
            };
        }));

    REQUIRE(server.register_resource(
        synapse::resource{.uri = "app://empty", .name = "Empty", .description = "Empty"},
        [](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result{};
        }));

    REQUIRE(server.register_resource(
        synapse::resource{
            .uri = "app://blob/exact",
            .name = "ExactBlob",
            .description = "Exact size",
            .mimeType = "application/octet-stream",
        },
        [&](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_blob(exact_bytes);
        }));

    REQUIRE(server.register_resource(
        synapse::resource{
            .uri = "app://blob/over",
            .name = "OverBlob",
            .description = "Over size",
            .mimeType = "application/octet-stream",
        },
        [&](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_blob(over_bytes);
        }));

    auto make_binary_block = [&](const std::string& kind, bool oversize) -> synapse::content_block {
        const auto& payload = oversize ? over_bytes : exact_bytes;
        if (kind == "image") {
            return synapse::image_content{.data = payload, .mimeType = "image/png"};
        }
        if (kind == "audio") {
            return synapse::audio_content{.data = payload, .mimeType = "audio/wav"};
        }
        return synapse::embedded_resource{
            .resource = synapse::resource_contents::from_blob(
                "app://embedded/bin", payload, "application/octet-stream"),
        };
    };

    REQUIRE(server.register_tool(
        make_simple_tool("binary_tool"),
        [&](const json& args, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result{
                .content = {make_binary_block(
                    args.value("kind", std::string{"image"}),
                    args.value("over", false))},
            };
        }));

    synapse::prompt bin_prompt{};
    bin_prompt.name = "binary_prompt";
    bin_prompt.description = "Binary size boundary prompt";
    bin_prompt.arguments = {
        synapse::prompt_argument{.name = "kind", .description = "Kind", .required = true},
        synapse::prompt_argument{.name = "over", .description = "Oversize", .required = true},
    };
    REQUIRE(server.register_prompt(
        bin_prompt,
        [&](const std::map<std::string, std::string>& args, const synapse::request_context&)
            -> std::expected<synapse::prompt_result, synapse::handler_error> {
            return synapse::prompt_result{
                .messages = {synapse::prompt_message{
                    .role = synapse::prompt_role::assistant,
                    .content = make_binary_block(args.at("kind"), args.at("over") == "true"),
                }},
            };
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    // Multi-content resource read checks fallback and custom uri/mimeType + byte-exact blob.
    const auto bundle = transport.request(1, "resources/read", {{"uri", "app://bundle"}});
    REQUIRE(bundle.contains("result"));
    REQUIRE(bundle["result"]["contents"].size() == 3);
    CHECK(bundle["result"]["contents"][0] == json{
        {"uri", "app://bundle"},
        {"mimeType", "text/plain"},
        {"text", "Inherited URI and MIME"},
    });
    CHECK(bundle["result"]["contents"][1]["uri"] == "app://bundle/part.bin");
    CHECK(bundle["result"]["contents"][1]["mimeType"] == "application/octet-stream");
    const auto bundle_blob =
        synapse::from_base64(bundle["result"]["contents"][1]["blob"].get<std::string>());
    REQUIRE(bundle_blob.has_value());
    CHECK(*bundle_blob == exact_bytes);
    CHECK(bundle["result"]["contents"][2] == json{
        {"uri", "app://bundle/notes.md"},
        {"mimeType", "text/markdown"},
        {"text", "# Notes"},
    });

    // Empty contents rejected with -32603.
    const auto empty_res = transport.request(2, "resources/read", {{"uri", "app://empty"}});
    REQUIRE(empty_res.contains("error"));
    CHECK(empty_res["error"]["code"] == -32603);

    // Exact max_binary_content_bytes resource succeeds; max + 1 fails with -32603.
    const auto exact_res = transport.request(3, "resources/read", {{"uri", "app://blob/exact"}});
    REQUIRE(exact_res.contains("result"));
    const auto decoded_exact =
        synapse::from_base64(exact_res["result"]["contents"][0]["blob"].get<std::string>());
    REQUIRE(decoded_exact.has_value());
    CHECK(*decoded_exact == exact_bytes);

    const auto over_res = transport.request(4, "resources/read", {{"uri", "app://blob/over"}});
    REQUIRE(over_res.contains("error"));
    CHECK(over_res["error"]["code"] == -32603);

    // Tool and prompt boundary checks for image, audio, and embedded blob.
    int id = 20;
    for (const char* kind : {"image", "audio", "blob"}) {
        INFO("Binary boundary kind=" << kind);

        const auto tool_ok = transport.request(
            id++, "tools/call", {{"name", "binary_tool"}, {"arguments", {{"kind", kind}, {"over", false}}}});
        REQUIRE(tool_ok.contains("result"));
        CHECK_FALSE(tool_ok["result"].contains("isError"));
        const std::string tool_b64 = (std::string_view(kind) == "blob")
            ? tool_ok["result"]["content"][0]["resource"]["blob"].get<std::string>()
            : tool_ok["result"]["content"][0]["data"].get<std::string>();
        const auto tool_dec = synapse::from_base64(tool_b64);
        REQUIRE(tool_dec.has_value());
        CHECK(*tool_dec == exact_bytes);

        const auto tool_over = transport.request(
            id++, "tools/call", {{"name", "binary_tool"}, {"arguments", {{"kind", kind}, {"over", true}}}});
        REQUIRE(tool_over.contains("result"));
        CHECK(tool_over["result"]["isError"] == true);
        CHECK(tool_over["result"]["content"] ==
              json::array({{{"type", "text"}, {"text", "Tool output rejected"}}}));

        const auto prompt_ok = transport.request(
            id++,
            "prompts/get",
            {{"name", "binary_prompt"}, {"arguments", {{"kind", kind}, {"over", "false"}}}});
        REQUIRE(prompt_ok.contains("result"));
        const auto& p_content = prompt_ok["result"]["messages"][0]["content"];
        const std::string prompt_b64 = (std::string_view(kind) == "blob")
            ? p_content["resource"]["blob"].get<std::string>()
            : p_content["data"].get<std::string>();
        const auto prompt_dec = synapse::from_base64(prompt_b64);
        REQUIRE(prompt_dec.has_value());
        CHECK(*prompt_dec == exact_bytes);

        const auto prompt_over = transport.request(
            id++,
            "prompts/get",
            {{"name", "binary_prompt"}, {"arguments", {{"kind", kind}, {"over", "true"}}}});
        REQUIRE(prompt_over.contains("error"));
        CHECK(prompt_over["error"]["code"] == -32603);
    }

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v050.rich_surface.metadata_icons_server_info_and_instructions", "[v050][rich_surface]") {
    constexpr std::size_t k_max_icon_bytes = 24;
    const std::string ok_data_icon_src = make_png_data_uri(k_max_icon_bytes);
    const std::string over_data_icon_src = make_png_data_uri(k_max_icon_bytes + 1);

    // 1. Minimal default server_info and absent instructions omit optional fields on initialize.
    {
        fake_transport transport;
        synapse::server server(transport);
        REQUIRE(server.start());
        const auto init = transport.initialize_session();
        CHECK_FALSE(init["result"].contains("instructions"));
        const auto& info = init["result"]["serverInfo"];
        CHECK(info == json{{"name", "synapse-mcp-server"}, {"version", "0.6.0"}});
        server.stop();
        REQUIRE(server.wait());
    }

    // 2. Full server_info, instructions, and populated vs minimal list descriptors.
    {
        fake_transport transport;
        synapse::server_info info{};
        info.name = "acme-mcp";
        info.version = "2.1.0";
        info.title = "Acme MCP";
        info.description = "Production server";
        info.websiteUrl = "https://example.org/acme";
        info.icons = {
            synapse::icon{
                .src = "https://example.org/logo.png",
                .mimeType = "image/png",
                .sizes = {"64x64"},
                .theme = synapse::icon_theme::light,
            },
            synapse::icon{
                .src = ok_data_icon_src,
                .mimeType = "image/png",
                .sizes = {"any"},
                .theme = synapse::icon_theme::dark,
            },
        };

        synapse::server_options options;
        options.instructions = "Prefer read-only tools first.";
        options.max_icon_data_bytes = k_max_icon_bytes;

        synapse::server server(transport, info, options);

        auto tool_fn = [](const json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text("ok");
        };
        auto res_fn = [](const synapse::request_context&)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            return synapse::resource_result::from_text("ok");
        };
        auto prompt_fn = [](const std::map<std::string, std::string>&, const synapse::request_context&)
            -> std::expected<synapse::prompt_result, synapse::handler_error> {
            return synapse::prompt_result{.messages = {synapse::prompt_message::user_text("ok")}};
        };

        // Registration negative controls: bad icons, oversized data icon, control chars.
        const std::vector<synapse::icon> bad_icons = {
            synapse::icon{.src = "javascript:alert(1)"},
            synapse::icon{.src = "file:///etc/passwd"},
            synapse::icon{.src = "data:text/html;base64,PGh0bWw+PC9odG1sPg=="},
            synapse::icon{.src = over_data_icon_src, .mimeType = "image/png"},
            synapse::icon{.src = "https://example.org/x.png", .mimeType = "text/html"},
            synapse::icon{.src = "https://example.org/x.png", .sizes = {"0x16"}},
        };
        for (const auto& bad_icon : bad_icons) {
            INFO("bad icon src=" << bad_icon.src);

            synapse::tool bad_tool = make_simple_tool("bad_icon_tool");
            bad_tool.icons = {bad_icon};
            const auto tr = server.register_tool(bad_tool, tool_fn);
            REQUIRE_FALSE(tr.has_value());
            CHECK(tr.error().code == synapse::sdk_errc::invalid_schema);

            synapse::resource bad_res{
                .uri = "app://bad-icon", .name = "Bad", .description = "d", .icons = {bad_icon}};
            const auto rr = server.register_resource(bad_res, res_fn);
            REQUIRE_FALSE(rr.has_value());
            CHECK(rr.error().code == synapse::sdk_errc::invalid_state);

            synapse::prompt bad_prompt{
                .name = "bad_icon_prompt", .description = "d", .icons = {bad_icon}};
            const auto pr = server.register_prompt(bad_prompt, prompt_fn);
            REQUIRE_FALSE(pr.has_value());
            CHECK(pr.error().code == synapse::sdk_errc::invalid_state);
        }

        // Control chars in tool title, tool annotations.title, resource title, prompt title, prompt_argument.title.
        {
            auto bad_tool_title = make_simple_tool("bad_title");
            bad_tool_title.title = std::string("Bad\x1bTitle");
            const auto r1 = server.register_tool(bad_tool_title, tool_fn);
            REQUIRE_FALSE(r1.has_value());
            CHECK(r1.error().code == synapse::sdk_errc::invalid_schema);

            auto bad_ann_title = make_simple_tool("bad_ann_title");
            bad_ann_title.annotations = synapse::tool_annotations{.title = std::string("Ann\x07Title")};
            const auto r2 = server.register_tool(bad_ann_title, tool_fn);
            REQUIRE_FALSE(r2.has_value());
            CHECK(r2.error().code == synapse::sdk_errc::invalid_schema);

            synapse::resource bad_res_title{
                .uri = "app://bad-title",
                .name = "Bad",
                .description = "d",
                .title = std::string("Res\x7fTitle"),
            };
            const auto r3 = server.register_resource(bad_res_title, res_fn);
            REQUIRE_FALSE(r3.has_value());
            CHECK(r3.error().code == synapse::sdk_errc::invalid_state);

            synapse::prompt bad_prompt_title{
                .name = "bad_p_title",
                .description = "d",
                .title = std::string("Prompt\x1bTitle"),
            };
            const auto r4 = server.register_prompt(bad_prompt_title, prompt_fn);
            REQUIRE_FALSE(r4.has_value());
            CHECK(r4.error().code == synapse::sdk_errc::invalid_state);

            synapse::prompt bad_arg_title{
                .name = "bad_arg_title",
                .description = "d",
                .arguments = {synapse::prompt_argument{
                    .name = "x", .description = "d", .required = true, .title = std::string("Arg\x01Title")}},
            };
            const auto r5 = server.register_prompt(bad_arg_title, prompt_fn);
            REQUIRE_FALSE(r5.has_value());
            CHECK(r5.error().code == synapse::sdk_errc::invalid_state);
        }

        // Register one minimal and one fully populated descriptor for tools, resources, prompts.
        REQUIRE(server.register_tool(make_simple_tool("a_min_tool"), tool_fn));
        synapse::tool full_tool{};
        full_tool.name = "b_full_tool";
        full_tool.description = "Full tool";
        full_tool.inputSchema = {{"type", "object"}};
        full_tool.title = "Full Tool Title";
        full_tool.outputSchema = {{"type", "object"}, {"properties", {{"ok", {{"type", "boolean"}}}}}};
        full_tool.annotations = synapse::tool_annotations{
            .title = "Annotated Tool",
            .readOnlyHint = true,
            .destructiveHint = false,
            .idempotentHint = true,
            .openWorldHint = false,
        };
        full_tool.icons = {synapse::icon{.src = ok_data_icon_src, .mimeType = "image/png", .sizes = {"32x32"}}};
        REQUIRE(server.register_tool(full_tool, tool_fn));

        REQUIRE(server.register_resource(
            synapse::resource{.uri = "app://a-min", .name = "Min", .description = "Min res"}, res_fn));
        REQUIRE(server.register_resource(
            synapse::resource{
                .uri = "app://b-full",
                .name = "Full",
                .description = "Full res",
                .mimeType = "application/json",
                .title = "Full Resource Title",
                .size = 1024,
                .annotations = synapse::content_annotations{
                    .audience = {synapse::role::user},
                    .priority = 0.5,
                    .lastModified = "2026-03-01T12:00:00Z",
                },
                .icons = {synapse::icon{
                    .src = "https://example.org/res.png", .theme = synapse::icon_theme::dark}},
            },
            res_fn));

        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "a_min_prompt",
                .description = "Min prompt",
                .arguments = {synapse::prompt_argument{.name = "q", .description = "Query", .required = false}},
            },
            prompt_fn));
        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "b_full_prompt",
                .description = "Full prompt",
                .arguments = {synapse::prompt_argument{
                    .name = "topic",
                    .description = "Topic to summarize",
                    .required = true,
                    .title = "Topic Title",
                }},
                .title = "Full Prompt Title",
                .icons = {synapse::icon{
                    .src = "https://example.org/prompt.png",
                    .mimeType = "image/png",
                    .sizes = {"any"},
                    .theme = synapse::icon_theme::light,
                }},
            },
            prompt_fn));

        REQUIRE(server.start());
        const auto init = transport.initialize_session();

        CHECK(init["result"]["instructions"] == "Prefer read-only tools first.");
        CHECK(init["result"]["serverInfo"] == json{
            {"name", "acme-mcp"},
            {"version", "2.1.0"},
            {"title", "Acme MCP"},
            {"description", "Production server"},
            {"websiteUrl", "https://example.org/acme"},
            {"icons",
             json::array({
                 {{"src", "https://example.org/logo.png"},
                  {"mimeType", "image/png"},
                  {"sizes", {"64x64"}},
                  {"theme", "light"}},
                 {{"src", ok_data_icon_src},
                  {"mimeType", "image/png"},
                  {"sizes", {"any"}},
                  {"theme", "dark"}},
             })},
        });

        // tools/list serialization check.
        const auto tools_list = transport.request(1, "tools/list");
        REQUIRE(tools_list["result"]["tools"].size() == 2);
        const auto& min_t = tools_list["result"]["tools"][0];
        CHECK(min_t == json{
            {"name", "a_min_tool"},
            {"description", "Test tool"},
            {"inputSchema", {{"type", "object"}}},
        });
        const auto& full_t = tools_list["result"]["tools"][1];
        CHECK(full_t == json{
            {"name", "b_full_tool"},
            {"description", "Full tool"},
            {"inputSchema", {{"type", "object"}}},
            {"title", "Full Tool Title"},
            {"outputSchema", {{"type", "object"}, {"properties", {{"ok", {{"type", "boolean"}}}}}}},
            {"annotations",
             {{"title", "Annotated Tool"},
              {"readOnlyHint", true},
              {"destructiveHint", false},
              {"idempotentHint", true},
              {"openWorldHint", false}}},
            {"icons",
             json::array({{{"src", ok_data_icon_src},
                           {"mimeType", "image/png"},
                           {"sizes", {"32x32"}}}})},
        });

        // resources/list serialization check.
        const auto res_list = transport.request(2, "resources/list");
        REQUIRE(res_list["result"]["resources"].size() == 2);
        CHECK(res_list["result"]["resources"][0] == json{
            {"uri", "app://a-min"},
            {"name", "Min"},
            {"description", "Min res"},
        });
        CHECK(res_list["result"]["resources"][1] == json{
            {"uri", "app://b-full"},
            {"name", "Full"},
            {"description", "Full res"},
            {"mimeType", "application/json"},
            {"title", "Full Resource Title"},
            {"size", 1024},
            {"annotations",
             {{"audience", {"user"}},
              {"priority", 0.5},
              {"lastModified", "2026-03-01T12:00:00Z"}}},
            {"icons", json::array({{{"src", "https://example.org/res.png"}, {"theme", "dark"}}})},
        });

        // prompts/list serialization check.
        const auto prompt_list = transport.request(3, "prompts/list");
        REQUIRE(prompt_list["result"]["prompts"].size() == 2);
        CHECK(prompt_list["result"]["prompts"][0] == json{
            {"name", "a_min_prompt"},
            {"description", "Min prompt"},
            {"arguments", json::array({{{"name", "q"}, {"description", "Query"}, {"required", false}}})},
        });
        CHECK(prompt_list["result"]["prompts"][1] == json{
            {"name", "b_full_prompt"},
            {"description", "Full prompt"},
            {"title", "Full Prompt Title"},
            {"arguments",
             json::array({{{"name", "topic"},
                           {"description", "Topic to summarize"},
                           {"required", true},
                           {"title", "Topic Title"}}})},
            {"icons",
             json::array({{{"src", "https://example.org/prompt.png"},
                           {"mimeType", "image/png"},
                           {"sizes", {"any"}},
                           {"theme", "light"}}})},
        });

        server.stop();
        REQUIRE(server.wait());
    }

    // 3. start() rejects invalid server_info and server_options limits.
    auto check_start_rejected = [](synapse::server_info bad_info, synapse::server_options bad_opts) {
        fake_transport transport;
        synapse::server server(transport, std::move(bad_info), std::move(bad_opts));
        const auto res = server.start();
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == synapse::sdk_errc::invalid_state);
    };

    {
        synapse::server_info i{};
        i.websiteUrl = "javascript:alert(1)";
        check_start_rejected(i, {});
    }
    {
        synapse::server_info i{};
        i.icons = {synapse::icon{.src = "javascript:alert(1)"}};
        check_start_rejected(i, {});
    }
    {
        synapse::server_info i{};
        i.icons = {synapse::icon{.src = "file:///etc/passwd"}};
        check_start_rejected(i, {});
    }
    {
        synapse::server_info i{};
        i.icons = {synapse::icon{.src = "data:text/html;base64,PGh0bWw+PC9odG1sPg=="}};
        check_start_rejected(i, {});
    }
    {
        synapse::server_info i{};
        i.icons = {synapse::icon{.src = over_data_icon_src}};
        synapse::server_options o;
        o.max_icon_data_bytes = k_max_icon_bytes;
        check_start_rejected(i, o);
    }
    {
        synapse::server_info i{};
        i.title = std::string("Title\x1b" "Bad");
        check_start_rejected(i, {});
    }
    {
        synapse::server_options o;
        o.instructions = std::string("Instructions\x07" "Bad");
        check_start_rejected({}, o);
    }
    {
        synapse::server_options o;
        o.max_binary_content_bytes = 0;
        check_start_rejected({}, o);
    }
    {
        synapse::server_options o;
        o.max_icon_data_bytes = 0;
        check_start_rejected({}, o);
    }
}

TEST_CASE("v050.rich_surface.request_context_v2_progress_token", "[v050][rich_surface]") {
    fake_transport transport;
    std::atomic<int> handler_calls{0};
    std::mutex capture_mutex;
    std::optional<synapse::progress_token> captured_progress;
    bool captured_has_progress = false;
    bool captured_deadline_absent = false;
    bool captured_can_report = true;
    bool captured_can_log = true;
    bool captured_report_result = true;
    bool captured_log_result = true;

    auto record_context = [&](const synapse::request_context& ctx) {
        ++handler_calls;
        std::lock_guard lock(capture_mutex);
        captured_progress = ctx.progress;
        captured_has_progress = ctx.has_progress_token();
        captured_deadline_absent = !ctx.deadline.has_value();
        captured_can_report = ctx.can_report_progress();
        captured_can_log = ctx.can_log();
        captured_report_result = ctx.report_progress(5.0, 10.0, "step");
        captured_log_result = ctx.log(synapse::log_level::info, "test-logger", {{"k", "v"}});
    };

    synapse::server server(transport);
    REQUIRE(server.register_tool(
        make_simple_tool("ctx_tool"),
        [&](const json&, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            record_context(ctx);
            return synapse::tool_result::from_text("ok");
        }));
    REQUIRE(server.register_resource(
        synapse::resource{.uri = "app://ctx", .name = "Ctx", .description = "Ctx"},
        [&](const synapse::request_context& ctx)
            -> std::expected<synapse::resource_result, synapse::handler_error> {
            record_context(ctx);
            return synapse::resource_result::from_text("ok");
        }));
    REQUIRE(server.register_prompt(
        synapse::prompt{.name = "ctx_prompt", .description = "Ctx"},
        [&](const std::map<std::string, std::string>&, const synapse::request_context& ctx)
            -> std::expected<synapse::prompt_result, synapse::handler_error> {
            record_context(ctx);
            return synapse::prompt_result{.messages = {synapse::prompt_message::user_text("ok")}};
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    auto assert_v2_invariants = [&](bool expect_token, const json& expected_wire_token = nullptr) {
        std::lock_guard lock(capture_mutex);
        CHECK(captured_has_progress == expect_token);
        CHECK(captured_progress.has_value() == expect_token);
        CHECK(captured_deadline_absent);
        CHECK(captured_can_report == expect_token);
        CHECK_FALSE(captured_can_log);
        CHECK(captured_report_result == expect_token);
        CHECK_FALSE(captured_log_result);
        const auto notifs = transport.drain_notifications();
        if (expect_token) {
            REQUIRE(notifs.size() == 1);
            CHECK(notifs[0]["method"] == "notifications/progress");
            CHECK(notifs[0]["params"]["progressToken"] == expected_wire_token);
            CHECK(notifs[0]["params"]["progress"] == 5.0);
            CHECK(notifs[0]["params"]["total"] == 10.0);
            CHECK(notifs[0]["params"]["message"] == "step");
        } else {
            CHECK(notifs.empty());
        }
    };

    // 1. String progressToken on tools/call.
    const auto str_tok = transport.request(
        1, "tools/call", {{"name", "ctx_tool"}, {"_meta", {{"progressToken", "tok-alpha-9"}}}});
    REQUIRE(str_tok.contains("result"));
    assert_v2_invariants(true, json("tok-alpha-9"));
    {
        std::lock_guard lock(capture_mutex);
        REQUIRE(std::holds_alternative<std::string>(*captured_progress));
        CHECK(std::get<std::string>(*captured_progress) == "tok-alpha-9");
    }

    // 2. Positive uint64_t > INT64_MAX progressToken on resources/read.
    const std::uint64_t above_i64_max =
        static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 42ULL;
    const auto u64_tok = transport.request(
        2, "resources/read", {{"uri", "app://ctx"}, {"_meta", {{"progressToken", above_i64_max}}}});
    REQUIRE(u64_tok.contains("result"));
    assert_v2_invariants(true, json(above_i64_max));
    {
        std::lock_guard lock(capture_mutex);
        REQUIRE(std::holds_alternative<std::uint64_t>(*captured_progress));
        CHECK(std::get<std::uint64_t>(*captured_progress) == above_i64_max);
    }

    // 3. Negative int64_t progressToken on prompts/get.
    const std::int64_t neg_token = -9876543210LL;
    const auto i64_tok = transport.request(
        3, "prompts/get", {{"name", "ctx_prompt"}, {"_meta", {{"progressToken", neg_token}}}});
    REQUIRE(i64_tok.contains("result"));
    assert_v2_invariants(true, json(neg_token));
    {
        std::lock_guard lock(capture_mutex);
        REQUIRE(std::holds_alternative<std::int64_t>(*captured_progress));
        CHECK(std::get<std::int64_t>(*captured_progress) == neg_token);
    }

    // 4. Absent _meta -> progress == std::nullopt.
    const auto no_meta = transport.request(4, "tools/call", {{"name", "ctx_tool"}});
    REQUIRE(no_meta.contains("result"));
    assert_v2_invariants(false);

    // 5. _meta without progressToken -> progress == std::nullopt.
    const auto other_meta = transport.request(
        5, "tools/call", {{"name", "ctx_tool"}, {"_meta", {{"traceId", "xyz"}}}});
    REQUIRE(other_meta.contains("result"));
    assert_v2_invariants(false);

    const int calls_before_invalid = handler_calls.load();
    CHECK(calls_before_invalid == 5);

    // 6. Invalid _meta (non-object) returns -32602 and never invokes handler.
    int id = 50;
    for (const json& bad_meta : {json(nullptr), json(42), json("meta"), json::array(), json(true)}) {
        INFO("bad_meta=" << bad_meta.dump());
        const auto reply = transport.request(
            id++, "tools/call", {{"name", "ctx_tool"}, {"_meta", bad_meta}});
        REQUIRE(reply.contains("error"));
        CHECK(reply["error"]["code"] == -32602);
    }

    // 7. Invalid _meta.progressToken returns -32602 and never invokes handler.
    const std::vector<json> bad_tokens = {
        json(true),
        json(false),
        json(1.5),
        json(nullptr),
        json::array({1}),
        json::object({{"a", 1}}),
        json(std::string("bad\x1btok")),
        json(std::string("bad\x01tok")),
        json(std::string("bad\x7ftok")),
    };
    for (const auto& bad_tok : bad_tokens) {
        INFO("bad_progressToken=" << bad_tok.dump());
        const auto reply = transport.request(
            id++, "tools/call", {{"name", "ctx_tool"}, {"_meta", {{"progressToken", bad_tok}}}});
        REQUIRE(reply.contains("error"));
        CHECK(reply["error"]["code"] == -32602);
    }

    CHECK(handler_calls.load() == calls_before_invalid);

    server.stop();
    REQUIRE(server.wait());
}

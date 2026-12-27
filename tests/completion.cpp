#include <synapse/server.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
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

    json request_no_params(int id, const char* method) {
        message({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}});
        return next();
    }

    json initialize_session() {
        auto reply = request(
            0,
            "initialize",
            {{"protocolVersion", "2025-11-25"},
             {"capabilities", json::object()},
             {"clientInfo", {{"name", "completion-test"}, {"version", "1.0.0"}}}});
        REQUIRE(reply.is_object());
        REQUIRE(reply.contains("result"));
        message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        return reply;
    }
};

synapse::resource_template_handler make_echo_template_handler(std::string tag) {
    return [tag = std::move(tag)](
               const std::string& uri,
               const std::map<std::string, std::string>& vars,
               const synapse::request_context&)
        -> std::expected<synapse::resource_result, synapse::handler_error> {
        json payload = {{"tag", tag}, {"uri", uri}, {"vars", vars}};
        return synapse::resource_result::from_text(payload.dump());
    };
}

} // namespace

TEST_CASE("v050.templates.sorting_dispatch_priority_and_decoding", "[v050][completion][templates]") {
    // 1. Lexicographical listing order vs static-first + registration-order matching.
    {
        fake_transport transport;
        std::atomic<int> static_hits{0};
        std::atomic<int> overlap_x_hits{0};
        std::atomic<int> overlap_y_hits{0};
        synapse::server server(transport);

        REQUIRE(server.register_resource(
            synapse::resource{
                .uri = "app://overlap/exact",
                .name = "StaticExact",
                .description = "Static wins over templates",
                .mimeType = "text/plain",
            },
            [&](const synapse::request_context&)
                -> std::expected<synapse::resource_result, synapse::handler_error> {
                ++static_hits;
                return synapse::resource_result::from_text("static-winner");
            }));

        // Deliberately register in non-sorted order: z, a, overlap/{x}, overlap/{y}, files.
        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://z/{id}",
                .name = "ZTemplate",
                .description = "Last lexicographically",
            },
            make_echo_template_handler("z")));

        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://a/{id}",
                .name = "ATemplate",
                .description = "First lexicographically",
                .mimeType = "application/json",
                .title = "A Title",
                .annotations = synapse::content_annotations{
                    .audience = {synapse::role::user},
                    .priority = 0.8,
                    .lastModified = "2026-04-01T00:00:00Z",
                },
                .icons = {synapse::icon{.src = "https://example.org/t.png", .mimeType = "image/png"}},
            },
            make_echo_template_handler("a")));

        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://overlap/{x}",
                .name = "OverlapX",
                .description = "Registered before Y",
            },
            [&](const std::string& uri,
                const std::map<std::string, std::string>& vars,
                const synapse::request_context&)
                -> std::expected<synapse::resource_result, synapse::handler_error> {
                ++overlap_x_hits;
                return synapse::resource_result::from_text(
                    json{{"winner", "x"}, {"uri", uri}, {"vars", vars}}.dump());
            }));

        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://overlap/{y}",
                .name = "OverlapY",
                .description = "Registered after X",
            },
            [&](const std::string& uri,
                const std::map<std::string, std::string>& vars,
                const synapse::request_context&)
                -> std::expected<synapse::resource_result, synapse::handler_error> {
                ++overlap_y_hits;
                return synapse::resource_result::from_text(
                    json{{"winner", "y"}, {"uri", uri}, {"vars", vars}}.dump());
            }));

        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://files/{dir}/{name}{?lang}",
                .name = "Files",
                .description = "Percent-decoded variables",
                .mimeType = "application/json",
            },
            make_echo_template_handler("files")));

        REQUIRE(server.start());
        const auto init = transport.initialize_session();
        CHECK(init["result"]["capabilities"]["resources"] == json::object());

        // resources/templates/list is sorted lexicographically by uriTemplate.
        const auto listed = transport.request(1, "resources/templates/list");
        REQUIRE(listed.contains("result"));
        const auto& entries = listed["result"]["resourceTemplates"];
        REQUIRE(entries.size() == 5);
        CHECK(entries[0]["uriTemplate"] == "app://a/{id}");
        CHECK(entries[1]["uriTemplate"] == "app://files/{dir}/{name}{?lang}");
        CHECK(entries[2]["uriTemplate"] == "app://overlap/{x}");
        CHECK(entries[3]["uriTemplate"] == "app://overlap/{y}");
        CHECK(entries[4]["uriTemplate"] == "app://z/{id}");

        // Verify metadata serialization on populated vs minimal template entries.
        CHECK(entries[0] == json{
            {"uriTemplate", "app://a/{id}"},
            {"name", "ATemplate"},
            {"description", "First lexicographically"},
            {"mimeType", "application/json"},
            {"title", "A Title"},
            {"annotations",
             {{"audience", {"user"}},
              {"priority", 0.8},
              {"lastModified", "2026-04-01T00:00:00Z"}}},
            {"icons", json::array({{{"src", "https://example.org/t.png"}, {"mimeType", "image/png"}}})},
        });
        CHECK(entries[4] == json{
            {"uriTemplate", "app://z/{id}"},
            {"name", "ZTemplate"},
            {"description", "Last lexicographically"},
        });

        // Static resource wins over overlapping template.
        const auto static_read = transport.request(2, "resources/read", {{"uri", "app://overlap/exact"}});
        REQUIRE(static_read.contains("result"));
        CHECK(static_read["result"]["contents"][0] == json{
            {"uri", "app://overlap/exact"},
            {"mimeType", "text/plain"},
            {"text", "static-winner"},
        });
        CHECK(static_hits.load() == 1);
        CHECK(overlap_x_hits.load() == 0);
        CHECK(overlap_y_hits.load() == 0);

        // First-registered overlapping template wins.
        const auto dyn_read = transport.request(3, "resources/read", {{"uri", "app://overlap/dynamic"}});
        REQUIRE(dyn_read.contains("result"));
        const auto dyn_json = json::parse(dyn_read["result"]["contents"][0]["text"].get<std::string>());
        CHECK(dyn_json == json{
            {"winner", "x"},
            {"uri", "app://overlap/dynamic"},
            {"vars", {{"x", "dynamic"}}},
        });
        CHECK(overlap_x_hits.load() == 1);
        CHECK(overlap_y_hits.load() == 0);

        // Unmatched valid URI returns -32002.
        const auto missing = transport.request(4, "resources/read", {{"uri", "app://none/here"}});
        REQUIRE(missing.contains("error"));
        CHECK(missing["error"]["code"] == -32002);

        // Percent-encoded slash (%2F) and UTF-8 bytes decode cleanly into variables map.
        const std::string encoded_uri =
            "app://files/parent%2Fchild/caf%C3%A9.txt?lang=vi%E1%BB%87t";
        const auto decoded_read = transport.request(5, "resources/read", {{"uri", encoded_uri}});
        REQUIRE(decoded_read.contains("result"));
        CHECK(decoded_read["result"]["contents"][0]["uri"] == encoded_uri);
        CHECK(decoded_read["result"]["contents"][0]["mimeType"] == "application/json");
        const auto decoded_json =
            json::parse(decoded_read["result"]["contents"][0]["text"].get<std::string>());
        const std::string expected_utf8_name = "caf\xC3\xA9.txt";
        const std::string expected_utf8_lang = "vi\xE1\xBB\x87t";
        CHECK(decoded_json["vars"]["dir"] == "parent/child");
        CHECK(decoded_json["vars"]["name"] == expected_utf8_name);
        CHECK(decoded_json["vars"]["lang"] == expected_utf8_lang);

        server.stop();
        REQUIRE(server.wait());
    }

    // 2. Reversed registration order ({y} before {x}) proves dispatch follows registration order, not sorted order.
    {
        fake_transport transport;
        synapse::server server(transport);

        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://overlap/{y}", .name = "YFirst", .description = "First"},
            make_echo_template_handler("y_first")));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://overlap/{x}", .name = "XSecond", .description = "Second"},
            make_echo_template_handler("x_second")));

        REQUIRE(server.start());
        (void)transport.initialize_session();

        const auto read = transport.request(1, "resources/read", {{"uri", "app://overlap/value"}});
        REQUIRE(read.contains("result"));
        const auto payload = json::parse(read["result"]["contents"][0]["text"].get<std::string>());
        CHECK(payload["tag"] == "y_first");
        CHECK(payload["vars"] == json{{"y", "value"}});

        server.stop();
        REQUIRE(server.wait());
    }
}

TEST_CASE("v050.templates.template_only_capability_and_validation", "[v050][completion][templates]") {
    fake_transport transport;
    synapse::server server(transport);
    auto handler = make_echo_template_handler("ok");

    // Register one valid template (0 static resources).
    REQUIRE(server.register_resource_template(
        synapse::resource_template{
            .uriTemplate = "app://items/{id}",
            .name = "Items",
            .description = "Template-only resource",
        },
        handler));

    // Invalid templates must return sdk_errc::invalid_schema without mutating registry.
    const std::vector<std::string> bad_templates = {
        "app://bad/{a}{b}",
        "app://bad/{id}/{id}",
        "app://bad/{path*}",
        "app://bad/{?q*}",
        "app://bad/{id:3}",
        "/relative/{id}",
        "{scheme}://host/{id}",
        "",
        "app://items/{id}", // duplicate uriTemplate
    };

    for (const auto& tmpl : bad_templates) {
        INFO("Rejected uriTemplate=" << tmpl);
        const auto res = server.register_resource_template(
            synapse::resource_template{.uriTemplate = tmpl, .name = "Bad", .description = "d"},
            handler);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == synapse::sdk_errc::invalid_schema);
    }

    // Empty handler and invalid descriptor fields also fail with invalid_schema.
    {
        const auto r1 = server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://ok/{id}", .name = "Ok", .description = "d"},
            nullptr);
        REQUIRE_FALSE(r1.has_value());
        CHECK(r1.error().code == synapse::sdk_errc::invalid_schema);

        const auto r2 = server.register_resource_template(
            synapse::resource_template{
                .uriTemplate = "app://ok/{id}",
                .name = "Ok",
                .description = "d",
                .icons = {synapse::icon{.src = "javascript:alert(1)"}},
            },
            handler);
        REQUIRE_FALSE(r2.has_value());
        CHECK(r2.error().code == synapse::sdk_errc::invalid_schema);
    }

    REQUIRE(server.start());
    const auto init = transport.initialize_session();

    // Template-only server MUST advertise capabilities.resources = {}.
    REQUIRE(init["result"]["capabilities"].contains("resources"));
    CHECK(init["result"]["capabilities"]["resources"] == json::object());
    CHECK_FALSE(init["result"]["capabilities"].contains("completions"));

    const auto static_list = transport.request(1, "resources/list");
    CHECK(static_list["result"]["resources"] == json::array());

    const auto tpl_list = transport.request(2, "resources/templates/list");
    REQUIRE(tpl_list["result"]["resourceTemplates"].size() == 1);
    CHECK(tpl_list["result"]["resourceTemplates"][0]["uriTemplate"] == "app://items/{id}");

    const auto read = transport.request(3, "resources/read", {{"uri", "app://items/42"}});
    REQUIRE(read.contains("result"));
    const auto payload = json::parse(read["result"]["contents"][0]["text"].get<std::string>());
    CHECK(payload["vars"] == json{{"id", "42"}});

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v050.completion.capabilities_registration_and_frozen_state", "[v050][completion][templates]") {
    auto dummy_prompt = [](const std::map<std::string, std::string>&, const synapse::request_context&)
        -> std::expected<synapse::prompt_result, synapse::handler_error> {
        return synapse::prompt_result{.messages = {synapse::prompt_message::user_text("ok")}};
    };
    auto dummy_completion = [](const synapse::completion_request&, const synapse::request_context&)
        -> std::expected<synapse::completion_result, synapse::handler_error> {
        return synapse::completion_result{.values = {"v1"}};
    };

    // 1. Server with 0 completers does NOT advertise capabilities.completions and returns -32601.
    {
        fake_transport transport;
        synapse::server server(transport);
        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "p1",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "arg", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://t/{id}", .name = "T", .description = "d"},
            make_echo_template_handler("t")));
        REQUIRE(server.start());
        const auto init = transport.initialize_session();
        CHECK_FALSE(init["result"]["capabilities"].contains("completions"));

        const auto reply = transport.request(
            1,
            "completion/complete",
            {{"ref", {{"type", "ref/prompt"}, {"name", "p1"}}},
             {"argument", {{"name", "arg"}, {"value", ""}}}});
        REQUIRE(reply.contains("error"));
        CHECK(reply["error"]["code"] == -32601);

        server.stop();
        REQUIRE(server.wait());
    }

    // 2. Each completer registration API individually advertises capabilities.completions = {}.
    for (int mode = 0; mode < 3; ++mode) {
        INFO("capability mode=" << mode);
        fake_transport transport;
        synapse::server server(transport);
        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "p1",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "arg", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://t/{id}", .name = "T", .description = "d"},
            make_echo_template_handler("t")));

        if (mode == 0) {
            REQUIRE(server.register_prompt_completion("p1", dummy_completion));
        } else if (mode == 1) {
            REQUIRE(server.register_resource_template_completion("app://t/{id}", dummy_completion));
        } else {
            REQUIRE(server.register_completion(dummy_completion));
        }

        REQUIRE(server.start());
        const auto init = transport.initialize_session();
        REQUIRE(init["result"]["capabilities"].contains("completions"));
        CHECK(init["result"]["capabilities"]["completions"] == json::object());
        server.stop();
        REQUIRE(server.wait());
    }

    // 3. Registration validation + frozen-registry invariant after start().
    {
        fake_transport transport;
        synapse::server server(transport);

        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "known_p",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "a", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://known/{id}", .name = "K", .description = "d"},
            make_echo_template_handler("k")));

        // Unknown target and empty handler failures.
        auto r = server.register_prompt_completion("unknown_p", dummy_completion);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        r = server.register_prompt_completion("known_p", nullptr);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        r = server.register_resource_template_completion("app://unknown/{id}", dummy_completion);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        r = server.register_resource_template_completion("app://known/{id}", nullptr);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        r = server.register_completion(nullptr);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        // First registration succeeds; duplicate fails.
        REQUIRE(server.register_prompt_completion("known_p", dummy_completion));
        r = server.register_prompt_completion("known_p", dummy_completion);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        REQUIRE(server.register_resource_template_completion("app://known/{id}", dummy_completion));
        r = server.register_resource_template_completion("app://known/{id}", dummy_completion);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        REQUIRE(server.register_completion(dummy_completion));
        r = server.register_completion(dummy_completion);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == synapse::sdk_errc::invalid_state);

        // Also register another prompt/template before start so frozen tests fail purely from state.
        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "other_p",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "a", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://other/{id}", .name = "O", .description = "d"},
            make_echo_template_handler("o")));

        REQUIRE(server.start());

        // ADR-007: dynamic registration succeeds while running and fails with invalid_state once stopped.
        auto d1 = server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://late/{id}", .name = "L", .description = "d"},
            make_echo_template_handler("l"));
        REQUIRE(d1.has_value());

        auto d2 = server.register_prompt_completion("other_p", dummy_completion);
        REQUIRE(d2.has_value());

        auto d3 = server.register_resource_template_completion("app://other/{id}", dummy_completion);
        REQUIRE(d3.has_value());

        REQUIRE(server.unregister_completion().has_value());
        auto d4 = server.register_completion(dummy_completion);
        REQUIRE(d4.has_value());

        server.stop();
        REQUIRE(server.wait());

        auto f1 = server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://stopped/{id}", .name = "S", .description = "d"},
            make_echo_template_handler("s"));
        REQUIRE_FALSE(f1.has_value());
        CHECK(f1.error().code == synapse::sdk_errc::invalid_state);

        auto f2 = server.register_prompt_completion("known_p", dummy_completion);
        REQUIRE_FALSE(f2.has_value());
        CHECK(f2.error().code == synapse::sdk_errc::invalid_state);

        auto f3 = server.register_resource_template_completion("app://known/{id}", dummy_completion);
        REQUIRE_FALSE(f3.has_value());
        CHECK(f3.error().code == synapse::sdk_errc::invalid_state);

        auto f4 = server.register_completion(dummy_completion);
        REQUIRE_FALSE(f4.has_value());
        CHECK(f4.error().code == synapse::sdk_errc::invalid_state);
    }
}

TEST_CASE("v050.completion.dispatch_priority_and_context_arguments", "[v050][completion][templates]") {
    auto dummy_prompt = [](const std::map<std::string, std::string>&, const synapse::request_context&)
        -> std::expected<synapse::prompt_result, synapse::handler_error> {
        return synapse::prompt_result{.messages = {synapse::prompt_message::user_text("ok")}};
    };

    // 1. Specific completers override fallback; fallback handles remaining registered targets.
    {
        fake_transport transport;
        std::atomic<int> prompt_specific_calls{0};
        std::atomic<int> template_specific_calls{0};
        std::atomic<int> fallback_calls{0};
        std::mutex seen_mutex;
        synapse::completion_request last_req{};

        synapse::server server(transport);

        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "p_spec",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "env", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "p_fall",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "region", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://t_spec/{id}", .name = "TS", .description = "d"},
            make_echo_template_handler("ts")));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://t_fall/{id}", .name = "TF", .description = "d"},
            make_echo_template_handler("tf")));

        REQUIRE(server.register_prompt_completion(
            "p_spec",
            [&](const synapse::completion_request& req, const synapse::request_context&)
                -> std::expected<synapse::completion_result, synapse::handler_error> {
                ++prompt_specific_calls;
                std::lock_guard lock(seen_mutex);
                last_req = req;
                return synapse::completion_result{.values = {"spec-prompt-" + req.argument_value}};
            }));

        REQUIRE(server.register_resource_template_completion(
            "app://t_spec/{id}",
            [&](const synapse::completion_request& req, const synapse::request_context&)
                -> std::expected<synapse::completion_result, synapse::handler_error> {
                ++template_specific_calls;
                std::lock_guard lock(seen_mutex);
                last_req = req;
                return synapse::completion_result{.values = {"spec-tpl-" + req.argument_value}};
            }));

        REQUIRE(server.register_completion(
            [&](const synapse::completion_request& req, const synapse::request_context&)
                -> std::expected<synapse::completion_result, synapse::handler_error> {
                ++fallback_calls;
                std::lock_guard lock(seen_mutex);
                last_req = req;
                return synapse::completion_result{.values = {"fallback-" + req.target}};
            }));

        REQUIRE(server.start());
        (void)transport.initialize_session();

        // Specific prompt wins over fallback and receives context.arguments accurately.
        const auto r1 = transport.request(
            1,
            "completion/complete",
            {{"ref", {{"type", "ref/prompt"}, {"name", "p_spec"}}},
             {"argument", {{"name", "env"}, {"value", "pr"}}},
             {"context", {{"arguments", {{"cluster", "eu-1"}, {"tier", "gold"}}}}}});
        REQUIRE(r1.contains("result"));
        CHECK(r1["result"] == json{{"completion", {{"values", {"spec-prompt-pr"}}}}});
        CHECK(prompt_specific_calls.load() == 1);
        CHECK(fallback_calls.load() == 0);
        {
            std::lock_guard lock(seen_mutex);
            CHECK(last_req.kind == synapse::completion_ref_kind::prompt);
            CHECK(last_req.target == "p_spec");
            CHECK(last_req.argument_name == "env");
            CHECK(last_req.argument_value == "pr");
            CHECK(last_req.context_arguments ==
                  std::map<std::string, std::string>{{"cluster", "eu-1"}, {"tier", "gold"}});
        }

        // Fallback handles other registered prompt.
        const auto r2 = transport.request(
            2,
            "completion/complete",
            {{"ref", {{"type", "ref/prompt"}, {"name", "p_fall"}}},
             {"argument", {{"name", "region"}, {"value", "us"}}},
             {"context", json::object()}});
        REQUIRE(r2.contains("result"));
        CHECK(r2["result"] == json{{"completion", {{"values", {"fallback-p_fall"}}}}});
        CHECK(fallback_calls.load() == 1);
        {
            std::lock_guard lock(seen_mutex);
            CHECK(last_req.kind == synapse::completion_ref_kind::prompt);
            CHECK(last_req.context_arguments.empty());
        }

        // Specific template wins over fallback.
        const auto r3 = transport.request(
            3,
            "completion/complete",
            {{"ref", {{"type", "ref/resource"}, {"uri", "app://t_spec/{id}"}}},
             {"argument", {{"name", "id"}, {"value", "42"}}}});
        REQUIRE(r3.contains("result"));
        CHECK(r3["result"] == json{{"completion", {{"values", {"spec-tpl-42"}}}}});
        CHECK(template_specific_calls.load() == 1);
        CHECK(fallback_calls.load() == 1);
        {
            std::lock_guard lock(seen_mutex);
            CHECK(last_req.kind == synapse::completion_ref_kind::resource_template);
            CHECK(last_req.target == "app://t_spec/{id}");
        }

        // Fallback handles other registered template.
        const auto r4 = transport.request(
            4,
            "completion/complete",
            {{"ref", {{"type", "ref/resource"}, {"uri", "app://t_fall/{id}"}}},
             {"argument", {{"name", "id"}, {"value", "9"}}}});
        REQUIRE(r4.contains("result"));
        CHECK(r4["result"] == json{{"completion", {{"values", {"fallback-app://t_fall/{id}"}}}}});
        CHECK(fallback_calls.load() == 2);

        // Invalid context forms rejected with -32602 without calling any handler.
        const int calls_before =
            prompt_specific_calls.load() + template_specific_calls.load() + fallback_calls.load();
        const std::vector<json> bad_contexts = {
            json(42),
            json(nullptr),
            json("ctx"),
            json::array(),
            json{{"arguments", 42}},
            json{{"arguments", nullptr}},
            json{{"arguments", json::array()}},
            json{{"arguments", {{"k", 123}}}},
            json{{"arguments", {{"k", nullptr}}}},
            json{{"arguments", {{"k", true}}}},
            json{{"arguments", {{"k", json::object()}}}},
        };
        int id = 20;
        for (const auto& bad_ctx : bad_contexts) {
            INFO("bad_context=" << bad_ctx.dump());
            const auto reply = transport.request(
                id++,
                "completion/complete",
                {{"ref", {{"type", "ref/prompt"}, {"name", "p_spec"}}},
                 {"argument", {{"name", "env"}, {"value", "a"}}},
                 {"context", bad_ctx}});
            REQUIRE(reply.contains("error"));
            CHECK(reply["error"]["code"] == -32602);
        }
        CHECK(prompt_specific_calls.load() + template_specific_calls.load() + fallback_calls.load() ==
              calls_before);

        server.stop();
        REQUIRE(server.wait());
    }

    // 2. Registered prompt/template with neither specific completer nor fallback returns empty values: [].
    {
        fake_transport transport;
        synapse::server server(transport);
        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "p_with",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "a", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_prompt(
            synapse::prompt{
                .name = "p_without",
                .description = "d",
                .arguments = {synapse::prompt_argument{.name = "a", .description = "d"}},
            },
            dummy_prompt));
        REQUIRE(server.register_resource_template(
            synapse::resource_template{.uriTemplate = "app://t_without/{id}", .name = "T", .description = "d"},
            make_echo_template_handler("t")));
        REQUIRE(server.register_prompt_completion(
            "p_with",
            [](const synapse::completion_request&, const synapse::request_context&)
                -> std::expected<synapse::completion_result, synapse::handler_error> {
                return synapse::completion_result{.values = {"hit"}};
            }));

        REQUIRE(server.start());
        (void)transport.initialize_session();

        const auto empty_prompt = transport.request(
            1,
            "completion/complete",
            {{"ref", {{"type", "ref/prompt"}, {"name", "p_without"}}},
             {"argument", {{"name", "a"}, {"value", ""}}}});
        REQUIRE(empty_prompt.contains("result"));
        CHECK(empty_prompt["result"] == json{{"completion", {{"values", json::array()}}}});

        const auto empty_tpl = transport.request(
            2,
            "completion/complete",
            {{"ref", {{"type", "ref/resource"}, {"uri", "app://t_without/{id}"}}},
             {"argument", {{"name", "id"}, {"value", ""}}}});
        REQUIRE(empty_tpl.contains("result"));
        CHECK(empty_tpl["result"] == json{{"completion", {{"values", json::array()}}}});

        server.stop();
        REQUIRE(server.wait());
    }
}

TEST_CASE("v050.completion.param_validation_and_output_gates", "[v050][completion][templates]") {
    fake_transport transport;
    std::atomic<int> handler_calls{0};
    std::atomic<bool> filter_op_ok{true};
    std::atomic<int> filter_calls{0};

    synapse::server_options options;
    options.filter_output = [&](std::string_view op,
                                std::string_view text,
                                const synapse::request_context&)
        -> std::expected<std::string, synapse::handler_error> {
        ++filter_calls;
        if (op != "completion/complete") {
            filter_op_ok = false;
        }
        if (text == "SECRET_REJECT") {
            return std::unexpected(synapse::handler_error{"private filter reject"});
        }
        if (text == "SECRET_REDACT") {
            return std::string("CLEAN_VALUE");
        }
        return std::string(text);
    };

    synapse::server server(transport, {}, options);

    REQUIRE(server.register_prompt(
        synapse::prompt{
            .name = "gate_prompt",
            .description = "d",
            .arguments = {synapse::prompt_argument{.name = "mode", .description = "d"}},
        },
        [](const std::map<std::string, std::string>&, const synapse::request_context&)
            -> std::expected<synapse::prompt_result, synapse::handler_error> {
            return synapse::prompt_result{.messages = {synapse::prompt_message::user_text("ok")}};
        }));

    REQUIRE(server.register_resource_template(
        synapse::resource_template{.uriTemplate = "app://docs/{slug}", .name = "Docs", .description = "d"},
        make_echo_template_handler("docs")));

    REQUIRE(server.register_completion(
        [&](const synapse::completion_request& req, const synapse::request_context&)
            -> std::expected<synapse::completion_result, synapse::handler_error> {
            ++handler_calls;
            const auto& mode = req.argument_value;
            if (mode == "exact_100") {
                synapse::completion_result res{};
                res.values.reserve(100);
                for (int i = 0; i < 100; ++i) {
                    res.values.push_back("v" + std::to_string(i));
                }
                res.total = 150;
                res.has_more = true;
                return res;
            }
            if (mode == "over_101") {
                synapse::completion_result res{};
                res.values.reserve(101);
                for (int i = 0; i < 101; ++i) {
                    res.values.push_back("v" + std::to_string(i));
                }
                return res;
            }
            if (mode == "bad_total") {
                return synapse::completion_result{
                    .values = {"a", "b"},
                    .total = 1,
                    .has_more = false,
                };
            }
            if (mode == "handler_err") {
                return std::unexpected(synapse::handler_error{"PRIVATE_COMPLETION_ERR"});
            }
            if (mode == "throw_err") {
                throw std::runtime_error("PRIVATE_EXCEPTION");
            }
            if (mode == "filter_redact") {
                return synapse::completion_result{
                    .values = {"keep", "SECRET_REDACT"},
                    .total = 2,
                    .has_more = false,
                };
            }
            if (mode == "filter_reject") {
                return synapse::completion_result{.values = {"ok", "SECRET_REJECT"}};
            }
            if (mode == "ctrl_char") {
                return synapse::completion_result{.values = {"ok", std::string("bad\x1bvalue")}};
            }
            return synapse::completion_result{.values = {std::string("\xff\xfe", 2)}};
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    // 1. Parameter & reference negative controls: every single one returns -32602 (or -32600 for primitive JSON-RPC params) and never invokes handler.
    CHECK(transport.request_no_params(1, "completion/complete")["error"]["code"] == -32602);
    CHECK(transport.request(2, "completion/complete", json(42))["error"]["code"] == -32600);
    const std::vector<json> bad_params = {
        json::array(),
        json::object(),
        json{{"ref", 42}, {"argument", {{"name", "mode"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}}, {"argument", 42}},
        json{{"ref", {{"type", "ref/tool"}, {"name", "gate_prompt"}}},
             {"argument", {{"name", "mode"}, {"value", ""}}}},
        json{{"ref", {{"type", 123}, {"name", "gate_prompt"}}},
             {"argument", {{"name", "mode"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}}}, {"argument", {{"name", "mode"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", 99}}},
             {"argument", {{"name", "mode"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", "unregistered_prompt"}}},
             {"argument", {{"name", "mode"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
             {"argument", {{"name", "unknown_arg"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/resource"}}}, {"argument", {{"name", "slug"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/resource"}, {"uri", 99}}},
             {"argument", {{"name", "slug"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/resource"}, {"uri", "app://unregistered/{slug}"}}},
             {"argument", {{"name", "slug"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/resource"}, {"uri", "app://docs/concrete"}}},
             {"argument", {{"name", "slug"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/resource"}, {"uri", "app://docs/{slug}"}}},
             {"argument", {{"name", "unknown_var"}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
             {"argument", {{"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
             {"argument", {{"name", "mode"}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
             {"argument", {{"name", 42}, {"value", ""}}}},
        json{{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
             {"argument", {{"name", "mode"}, {"value", 42}}}},
    };

    int id = 10;
    for (const auto& p : bad_params) {
        INFO("bad completion params=" << p.dump());
        const auto reply = transport.request(id++, "completion/complete", p);
        REQUIRE(reply.contains("error"));
        CHECK(reply["error"]["code"] == -32602);
    }
    CHECK(handler_calls.load() == 0);

    // 2. Output gate: 100 values succeeds with total and hasMore.
    const auto exact_100 = transport.request(
        100,
        "completion/complete",
        {{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
         {"argument", {{"name", "mode"}, {"value", "exact_100"}}}});
    REQUIRE(exact_100.contains("result"));
    CHECK(exact_100["result"]["completion"]["values"].size() == 100);
    CHECK(exact_100["result"]["completion"]["values"][0] == "v0");
    CHECK(exact_100["result"]["completion"]["values"][99] == "v99");
    CHECK(exact_100["result"]["completion"]["total"] == 150);
    CHECK(exact_100["result"]["completion"]["hasMore"] == true);

    // 3. Output gate: filter_output redacts value cleanly.
    const auto redacted = transport.request(
        101,
        "completion/complete",
        {{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
         {"argument", {{"name", "mode"}, {"value", "filter_redact"}}}});
    REQUIRE(redacted.contains("result"));
    CHECK(redacted["result"] == json{
        {"completion", {{"values", {"keep", "CLEAN_VALUE"}}, {"total", 2}, {"hasMore", false}}},
    });
    CHECK(redacted.dump().find("SECRET_REDACT") == std::string::npos);

    // 4. Output gate failures: 101 values, total < size, handler_error, exception, filter reject, control char, bad UTF-8.
    int gate_id = 110;
    for (const char* bad_mode :
         {"over_101", "bad_total", "handler_err", "throw_err", "filter_reject", "ctrl_char", "bad_utf8"}) {
        INFO("bad output mode=" << bad_mode);
        const auto reply = transport.request(
            gate_id++,
            "completion/complete",
            {{"ref", {{"type", "ref/prompt"}, {"name", "gate_prompt"}}},
             {"argument", {{"name", "mode"}, {"value", bad_mode}}}});
        REQUIRE(reply.contains("error"));
        CHECK(reply["error"]["code"] == -32603);
        const std::string dumped = reply.dump();
        CHECK(dumped.find("PRIVATE_") == std::string::npos);
        CHECK(dumped.find("SECRET_") == std::string::npos);
        CHECK(dumped.find("private filter") == std::string::npos);
    }

    CHECK(filter_calls.load() > 0);
    CHECK(filter_op_ok.load());

    server.stop();
    REQUIRE(server.wait());
}

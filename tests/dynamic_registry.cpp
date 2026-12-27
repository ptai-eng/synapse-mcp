#include <synapse/server.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct dyn_transport {
    std::function<void(const json&)> message;
    std::function<void(synapse::close_reason)> closed;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<json> responses;
    std::vector<json> notifications;
    std::atomic<bool> stopped{false};

    std::expected<void, synapse::sdk_error> start(
        decltype(message) on_message,
        decltype(closed) on_closed = {}) {
        message = std::move(on_message);
        closed = std::move(on_closed);
        return {};
    }

    std::expected<void, synapse::sdk_error> send(const json& wire) {
        std::lock_guard lock(mutex);
        if (!wire.contains("id") && wire.contains("method")) {
            notifications.push_back(wire);
        } else {
            responses.push_back(wire);
        }
        changed.notify_all();
        return {};
    }

    void stop() noexcept {
        if (!stopped.exchange(true) && closed) {
            closed(synapse::close_reason::requested_stop);
        }
    }

    std::expected<void, synapse::sdk_error> wait() { return {}; }
    std::expected<bool, synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }

    json request(int id, std::string method, json params = json::object()) {
        message({{"jsonrpc", "2.0"}, {"id", id}, {"method", std::move(method)}, {"params", std::move(params)}});
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, 3s, [&] { return !responses.empty(); })) return nullptr;
        auto wire = std::move(responses.front());
        responses.erase(responses.begin());
        return wire;
    }

    json initialize_session() {
        auto reply = request(0, "initialize", {
            {"protocolVersion", "2025-11-25"},
            {"capabilities", json::object()},
            {"clientInfo", {{"name", "dyn-test"}, {"version", "1.0"}}}
        });
        REQUIRE(reply.contains("result"));
        message({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        return reply;
    }

    std::vector<json> drain_notifications() {
        std::lock_guard lock(mutex);
        std::vector<json> out;
        out.swap(notifications);
        return out;
    }
};

synapse::tool make_tool(std::string name, std::string desc = "tool") {
    return synapse::tool{
        .name = std::move(name),
        .description = std::move(desc),
        .inputSchema = {{"type", "object"}}
    };
}

synapse::tool_handler text_tool(std::string payload) {
    return [p = std::move(payload)](const json&, const synapse::request_context&)
        -> std::expected<synapse::tool_result, synapse::handler_error> {
        return synapse::tool_result::from_text(p);
    };
}

synapse::resource_handler text_resource(std::string payload) {
    return [p = std::move(payload)](const synapse::request_context&)
        -> std::expected<synapse::resource_result, synapse::handler_error> {
        return synapse::resource_result::from_text(p);
    };
}

synapse::resource_template_handler text_template(std::string tag) {
    return [t = std::move(tag)](const std::string&, const std::map<std::string, std::string>& vars,
                                const synapse::request_context&)
        -> std::expected<synapse::resource_result, synapse::handler_error> {
        const auto it = vars.find("id");
        return synapse::resource_result::from_text(t + ":" + (it != vars.end() ? it->second : ""));
    };
}

synapse::prompt_handler text_prompt(std::string payload) {
    return [p = std::move(payload)](const std::map<std::string, std::string>&,
                                    const synapse::request_context&)
        -> std::expected<synapse::prompt_result, synapse::handler_error> {
        return synapse::prompt_result{.messages = {synapse::prompt_message::user_text(p)}};
    };
}

synapse::completion_handler fixed_completion(std::string value) {
    return [v = std::move(value)](const synapse::completion_request&, const synapse::request_context&)
        -> std::expected<synapse::completion_result, synapse::handler_error> {
        return synapse::completion_result{.values = {v}, .total = 1, .has_more = false};
    };
}

} // namespace

TEST_CASE("v060.dynamic.crud_batch_rollback_list_changed_and_cascade", "[v060][dynamic]") {
    dyn_transport transport;
    synapse::server_options options;
    options.enable_tools_list_changed = true;
    options.enable_resources_list_changed = true;
    options.enable_prompts_list_changed = true;

    synapse::server server(transport, {}, options);

    // Register initial items during configuring (no list_changed emitted before ready).
    REQUIRE(server.register_tool(make_tool("t1"), text_tool("v1")));
    REQUIRE(server.register_resource({"app://r1", "R1", "", std::nullopt}, text_resource("rv1")));
    REQUIRE(server.register_resource_template({"app://tpl/{id}", "T1", "", std::nullopt}, text_template("first")));
    REQUIRE(server.register_resource_template({"app://tpl/{id}/sub", "T2", "", std::nullopt}, text_template("second")));
    REQUIRE(server.register_prompt({"p1", "P1", {{"arg", "A", false}}}, text_prompt("pv1")));
    REQUIRE(server.register_prompt_completion("p1", fixed_completion("pc1")));
    REQUIRE(server.register_resource_template_completion("app://tpl/{id}", fixed_completion("tc1")));

    REQUIRE(server.start());
    const auto init = transport.initialize_session();
    const auto& caps = init["result"]["capabilities"];
    CHECK(caps["tools"] == json{{"listChanged", true}});
    CHECK(caps["resources"] == json{{"listChanged", true}});
    CHECK(caps["prompts"] == json{{"listChanged", true}});
    CHECK(caps["completions"] == json::object());
    CHECK(transport.drain_notifications().empty());

    // 1. Replace tool, resource, template (preserves slot order!), prompt (preserves completions!).
    REQUIRE(server.replace_tool(make_tool("t1", "v2"), text_tool("v2")));
    REQUIRE(server.replace_resource({"app://r1", "R1-v2", "", std::nullopt}, text_resource("rv2")));
    REQUIRE(server.replace_resource_template({"app://tpl/{id}", "T1-v2", "", std::nullopt}, text_template("first-v2")));
    REQUIRE(server.replace_prompt({"p1", "P1-v2", {{"arg", "A", false}}}, text_prompt("pv2")));

    auto notifs = transport.drain_notifications();
    REQUIRE(notifs.size() == 4);
    CHECK(notifs[0]["method"] == "notifications/tools/list_changed");
    CHECK_FALSE(notifs[0].contains("params"));
    CHECK(notifs[1]["method"] == "notifications/resources/list_changed");
    CHECK(notifs[2]["method"] == "notifications/resources/list_changed");
    CHECK(notifs[3]["method"] == "notifications/prompts/list_changed");

    CHECK(transport.request(1, "tools/call", {{"name", "t1"}})["result"]["content"][0]["text"] == "v2");
    CHECK(transport.request(2, "resources/read", {{"uri", "app://r1"}})["result"]["contents"][0]["text"] == "rv2");
    CHECK(transport.request(3, "resources/read", {{"uri", "app://tpl/abc"}})["result"]["contents"][0]["text"] == "first-v2:abc");
    CHECK(transport.request(4, "prompts/get", {{"name", "p1"}})["result"]["messages"][0]["content"]["text"] == "pv2");
    // Prompt & template completions preserved across replace_prompt / replace_resource_template.
    CHECK(transport.request(5, "completion/complete", {
        {"ref", {{"type", "ref/prompt"}, {"name", "p1"}}},
        {"argument", {{"name", "arg"}, {"value", ""}}}
    })["result"]["completion"]["values"] == json::array({"pc1"}));

    // 2. Atomic batch coalesces multiple ops into <=1 list_changed per category in deterministic order (tools, resources, prompts).
    synapse::registry_batch batch;
    batch.register_tool(make_tool("t2"), text_tool("t2"))
         .register_tool(make_tool("t3"), text_tool("t3"))
         .register_resource({"app://r2", "R2", "", std::nullopt}, text_resource("r2"))
         .register_prompt({"p2", "P2", {{"x", "X", false}}}, text_prompt("p2"))
         .register_prompt_completion("p2", fixed_completion("pc2"));
    CHECK(batch.size() == 5);
    CHECK_FALSE(batch.empty());
    REQUIRE(server.update_registry(std::move(batch)));

    auto batch_notifs = transport.drain_notifications();
    REQUIRE(batch_notifs.size() == 3);
    CHECK(batch_notifs[0]["method"] == "notifications/tools/list_changed");
    CHECK(batch_notifs[1]["method"] == "notifications/resources/list_changed");
    CHECK(batch_notifs[2]["method"] == "notifications/prompts/list_changed");

    // 3. Empty batch is a no-op with zero notifications.
    synapse::registry_batch empty_batch;
    CHECK(empty_batch.empty());
    REQUIRE(server.update_registry(std::move(empty_batch)));
    CHECK(transport.drain_notifications().empty());

    // 4. Atomic rollback on failed mid-batch schema/validation error: zero partial mutation, zero notifications.
    synapse::registry_batch bad_batch;
    bad_batch.register_tool(make_tool("t_should_rollback"), text_tool("nope"))
             .register_tool(synapse::tool{.name = "t_bad_schema", .description = "bad", .inputSchema = {{"type", "array"}}},
                            text_tool("bad"));
    const auto failed = server.update_registry(std::move(bad_batch));
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().code == synapse::sdk_errc::invalid_schema);
    CHECK(transport.drain_notifications().empty());
    const auto tools_after_fail = transport.request(6, "tools/list")["result"]["tools"];
    CHECK(tools_after_fail.size() == 3);

    // 5. Completion cascade cleanup & dynamic completions gating (-32601 when all completers removed).
    REQUIRE(server.unregister_prompt("p1"));
    REQUIRE(server.unregister_prompt("p2"));
    REQUIRE(server.unregister_resource_template("app://tpl/{id}"));
    (void)transport.drain_notifications();
    // All completers were cascaded out -> completion/complete returns -32601.
    const auto no_comp = transport.request(7, "completion/complete", {
        {"ref", {{"type", "ref/resource"}, {"uri", "app://tpl/{id}/sub"}}},
        {"argument", {{"name", "id"}, {"value", ""}}}
    });
    REQUIRE(no_comp.contains("error"));
    CHECK(no_comp["error"]["code"] == -32601);

    // Completion-only mutation emits zero list_changed notifications and re-enables completion/complete.
    REQUIRE(server.register_completion(fixed_completion("fallback")));
    CHECK(transport.drain_notifications().empty());
    CHECK(transport.request(8, "completion/complete", {
        {"ref", {{"type", "ref/resource"}, {"uri", "app://tpl/{id}/sub"}}},
        {"argument", {{"name", "id"}, {"value", ""}}}
    })["result"]["completion"]["values"] == json::array({"fallback"}));

    server.stop();
    REQUIRE(server.wait());

    // Stopped rejects all mutations including empty batch.
    CHECK(server.unregister_tool("t1").error().code == synapse::sdk_errc::invalid_state);
    CHECK(server.update_registry(synapse::registry_batch{}).error().code == synapse::sdk_errc::invalid_state);
}

TEST_CASE("v060.dynamic.per_category_cursor_generation_isolation", "[v060][dynamic][pagination]") {
    dyn_transport transport;
    synapse::server_options options;
    options.list_page_size = 1;
    // listChanged intentionally false: mutation still bumps generation without emitting list_changed.
    synapse::server server(transport, {}, options);

    REQUIRE(server.register_tool(make_tool("t1"), text_tool("1")));
    REQUIRE(server.register_tool(make_tool("t2"), text_tool("2")));
    REQUIRE(server.register_resource({"app://r1", "R1", "", std::nullopt}, text_resource("1")));
    REQUIRE(server.register_resource({"app://r2", "R2", "", std::nullopt}, text_resource("2")));
    REQUIRE(server.register_resource_template({"app://a/{id}", "A", "", std::nullopt}, text_template("a")));
    REQUIRE(server.register_resource_template({"app://b/{id}", "B", "", std::nullopt}, text_template("b")));
    REQUIRE(server.register_prompt({"p1", "P1", {}}, text_prompt("1")));
    REQUIRE(server.register_prompt({"p2", "P2", {}}, text_prompt("2")));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    const std::string tools_c0 = transport.request(1, "tools/list")["result"]["nextCursor"].get<std::string>();
    const std::string res_c0 = transport.request(2, "resources/list")["result"]["nextCursor"].get<std::string>();
    const std::string tpl_c0 = transport.request(3, "resources/templates/list")["result"]["nextCursor"].get<std::string>();
    const std::string prompt_c0 = transport.request(4, "prompts/list")["result"]["nextCursor"].get<std::string>();

    // Mutate tools ONLY -> tools_c0 becomes stale (-32602); resources/templates/prompts stay valid!
    REQUIRE(server.register_tool(make_tool("t3"), text_tool("3")));
    CHECK(transport.drain_notifications().empty()); // listChanged=false suppresses push.

    CHECK(transport.request(5, "tools/list", {{"cursor", tools_c0}})["error"]["code"] == -32602);
    CHECK(transport.request(6, "resources/list", {{"cursor", res_c0}}).contains("result"));
    CHECK(transport.request(7, "resources/templates/list", {{"cursor", tpl_c0}}).contains("result"));
    CHECK(transport.request(8, "prompts/list", {{"cursor", prompt_c0}}).contains("result"));

    // Mutate static resource ONLY -> res_c0 becomes stale (-32602); template cursor tpl_c0 stays valid!
    REQUIRE(server.register_resource({"app://r3", "R3", "", std::nullopt}, text_resource("3")));
    CHECK(transport.request(9, "resources/list", {{"cursor", res_c0}})["error"]["code"] == -32602);
    CHECK(transport.request(10, "resources/templates/list", {{"cursor", tpl_c0}}).contains("result"));

    // Fresh page-1 cursor on tools works after mutation.
    const std::string tools_c1 = transport.request(11, "tools/list")["result"]["nextCursor"].get<std::string>();
    CHECK(tools_c1 != tools_c0);
    CHECK(transport.request(12, "tools/list", {{"cursor", tools_c1}}).contains("result"));

    server.stop();
    REQUIRE(server.wait());
}

TEST_CASE("v060.dynamic.reentrant_mutation_from_handler_and_filter_output", "[v060][dynamic][reentrancy]") {
    dyn_transport transport;
    synapse::server_options options;
    options.enable_tools_list_changed = true;
    options.enable_logging = true;
    synapse::server* server_ptr = nullptr;

    std::atomic<bool> mutated_in_filter{false};
    options.filter_output = [&](std::string_view op, std::string_view text, const synapse::request_context&)
        -> std::expected<std::string, synapse::handler_error> {
        if (op == "tools/call" && text == "trigger-filter-mutate" && server_ptr) {
            mutated_in_filter = server_ptr->register_tool(
                make_tool("added_from_filter"), text_tool("from-filter")).has_value();
        }
        return std::string(text);
    };

    synapse::server server(transport, {}, options);
    server_ptr = &server;

    REQUIRE(server.register_tool(
        make_tool("self_mutator"),
        [&](const json&, const synapse::request_context& ctx)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            REQUIRE(server.register_tool(make_tool("added_from_handler"), text_tool("from-handler")));
            (void)ctx.log(synapse::log_level::info, "mutator", json{{"ok", true}});
            return synapse::tool_result::from_text("trigger-filter-mutate");
        }));

    REQUIRE(server.start());
    (void)transport.initialize_session();

    const auto reply = transport.request(1, "tools/call", {{"name", "self_mutator"}});
    REQUIRE(reply.contains("result"));
    CHECK(mutated_in_filter.load());

    CHECK(transport.request(2, "tools/call", {{"name", "added_from_handler"}})["result"]["content"][0]["text"] == "from-handler");
    CHECK(transport.request(3, "tools/call", {{"name", "added_from_filter"}})["result"]["content"][0]["text"] == "from-filter");

    server.stop();
    REQUIRE(server.wait());
}

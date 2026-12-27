#include <synapse/server.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <condition_variable>
#include <limits>
#include <map>
#include <thread>
#include <type_traits>

static_assert(std::is_same_v<synapse::schema_catalog, std::map<std::string, nlohmann::json>>);
static_assert(std::is_same_v<synapse::detail::schema_catalog, synapse::schema_catalog>);

namespace {
using json = nlohmann::json;
struct transport {
 std::function<void(const json&)> message; std::function<void(synapse::close_reason)> closed;
 std::mutex mutex; std::condition_variable changed; std::vector<json> output; std::atomic<bool> stopped=false;
 std::atomic<std::size_t> frame_capacity{1'048'576};
 std::size_t max_encoded_frame_bytes() const noexcept { return frame_capacity.load(); }
 std::expected<void,synapse::sdk_error> start(decltype(message) m, decltype(closed) c) { message=std::move(m); closed=std::move(c); return {}; }
 std::expected<void,synapse::sdk_error> send(const json& j) { std::lock_guard l(mutex); output.push_back(j); changed.notify_all(); return {}; }
 void stop() noexcept { if (!stopped.exchange(true)) { if(closed) closed(synapse::close_reason::requested_stop); } }
 std::expected<void,synapse::sdk_error> wait() { return {}; }
 std::expected<bool,synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }
 json next() { std::unique_lock l(mutex); if(!changed.wait_for(l,std::chrono::seconds(3),[&]{return !output.empty();})) return nullptr; auto j=output.front(); output.erase(output.begin()); return j; }
};
json call(int id, const char* method, json params=json::object()) { return {{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",std::move(params)}}; }
void ready(transport& t) { t.message(call(0,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",json::object()},{"clientInfo",{{"name","test"},{"version","1"}}}})); REQUIRE(t.next()["result"]["capabilities"].contains("tools")); t.message({{"jsonrpc","2.0"},{"method","notifications/initialized"}}); }
}
TEST_CASE("M1.tools.validation_and_results", "[M1][tools]") {
 transport t; std::atomic<int> count=0; std::thread::id worker; synapse::server s(t);
 synapse::tool desc{"echo","Echo",{{"type","object"},{"properties",{{"value",{{"type","string"}}}}},{"additionalProperties",false}}};
 auto handler=[&](const json& args,const synapse::request_context&) -> std::expected<synapse::tool_result,synapse::handler_error> { ++count; worker=std::this_thread::get_id(); if(args.value("value","")=="domain") return std::unexpected(synapse::handler_error{"public error"}); if(args.value("value","")=="throw") throw std::runtime_error("secret exception"); return synapse::tool_result::from_text(args.value("value","empty")); };
 REQUIRE(s.register_tool(desc,handler)); CHECK_FALSE(s.register_tool(desc,handler));
 auto bad=desc; bad.name="bad"; bad.inputSchema={{"type","array"}}; CHECK_FALSE(s.register_tool(bad,handler));
 bad.inputSchema={{"type","object"},{"required",7}}; CHECK_FALSE(s.register_tool(bad,handler));
 REQUIRE(s.start());
 // ADR-007: dynamic tool registration succeeds while running and fails once stopped.
 REQUIRE(s.register_tool({"late","",{{"type","object"}}},handler));
 REQUIRE(s.unregister_tool("late"));
 ready(t);
 t.message(call(1,"tools/list")); auto list=t.next(); REQUIRE(list["result"]["tools"].size()==1); CHECK(list["result"]["tools"][0]["name"]=="echo");
 t.message(call(2,"tools/call",{{"name","echo"}})); CHECK(t.next()["result"]["content"][0]["text"]=="empty"); CHECK(worker!=std::this_thread::get_id());
 t.message(call(3,"tools/call",{{"name","echo"},{"arguments",{{"value","hello"}}}})); CHECK(t.next()["result"]["content"][0]["text"]=="hello");
 int bad_id=40;
 for (auto p : {json{{"name","missing"}}, json{{"name","echo"},{"arguments",42}}, json{{"name",42}}}) { t.message(call(bad_id++,"tools/call",p)); CHECK(t.next()["error"]["code"]==-32602); }
 CHECK(count==2);
 t.message(call(5,"tools/call",{{"name","echo"},{"arguments",{{"value",123},{"secret","SECRET_INSTANCE"}}}})); auto mismatch=t.next(); CHECK(mismatch["result"]["isError"]==true); CHECK(mismatch.dump().find("SECRET_INSTANCE")==std::string::npos); CHECK(count==2);
 t.message(call(6,"tools/call",{{"name","echo"},{"arguments",{{"value","domain"}}}})); auto domain=t.next(); CHECK(domain["result"]["isError"]==true); CHECK(domain["result"]["content"][0]["text"]=="public error");
 t.message(call(7,"tools/call",{{"name","echo"},{"arguments",{{"value","throw"}}}})); auto err=t.next(); CHECK(err["error"]["code"]==-32603); CHECK(err.dump().find("secret exception")==std::string::npos);
 s.stop(); REQUIRE(s.wait());
 CHECK_FALSE(s.register_tool({"after_stop","",{{"type","object"}}},handler));
}

TEST_CASE("M1.tools.schema_error_sanitized_pointers", "[M1][tools]") {
 transport t; std::atomic<int> count=0; synapse::server s(t);
 const std::string key_240(240, 'p');
 const std::string key_256(256, 'q');
 auto handler=[&](const json&, const synapse::request_context&) -> std::expected<synapse::tool_result,synapse::handler_error> {
  ++count; return synapse::tool_result::from_text("ok");
 };
 REQUIRE(s.register_tool({"typed","Typed",{{"type","object"},{"properties",{{"count",{{"type","integer"}}}}},{"required",{"count"}},{"additionalProperties",false}}}, handler));
 REQUIRE(s.register_tool({"minprops","MinProps",{{"type","object"},{"minProperties",1}}}, handler));
 REQUIRE(s.register_tool({"long_schema","LongSchema",{{"type","object"},{"properties",{{key_240,{{"type","integer"}}}}}}}, handler));
 REQUIRE(s.register_tool({"long_both","LongBoth",{{"type","object"},{"properties",{{key_256,{{"type","integer"}}}}}}}, handler));
 REQUIRE(s.start()); ready(t);

 // Both sanitized instance and schema pointers reported; raw instance value never leaked.
 t.message(call(1,"tools/call",{{"name","typed"},{"arguments",{{"count","SECRET_INSTANCE"}}}}));
 auto both = t.next();
 REQUIRE(both.contains("result"));
 CHECK_FALSE(both.contains("error"));
 CHECK(both["result"]["isError"] == true);
 const auto both_text = both["result"]["content"][0]["text"].get<std::string>();
 CHECK(both_text == "Tool arguments do not match schema (instance: /count, schema: /properties/count/type)");
 CHECK(both.dump().find("SECRET_INSTANCE") == std::string::npos);

 // Schema-pointer-only branch (empty instance_pointer at root).
 t.message(call(2,"tools/call",{{"name","minprops"},{"arguments",json::object()}}));
 auto schema_only = t.next();
 REQUIRE(schema_only.contains("result"));
 CHECK_FALSE(schema_only.contains("error"));
 CHECK(schema_only["result"]["isError"] == true);
 CHECK(schema_only["result"]["content"][0]["text"] == "Tool arguments do not match schema (schema: /minProperties)");

 // Instance-pointer-only branch (schema_pointer > 256 bytes dropped, instance_pointer 241 bytes kept).
 t.message(call(3,"tools/call",{{"name","long_schema"},{"arguments",{{key_240,"SECRET_INSTANCE"}}}}));
 auto instance_only = t.next();
 REQUIRE(instance_only.contains("result"));
 CHECK_FALSE(instance_only.contains("error"));
 CHECK(instance_only["result"]["isError"] == true);
 CHECK(instance_only["result"]["content"][0]["text"] == "Tool arguments do not match schema (instance: /" + key_240 + ")");
 CHECK(instance_only.dump().find("SECRET_INSTANCE") == std::string::npos);

 // Both pointers > 256 bytes fall back safely to short message and fit tight frame capacity.
 t.frame_capacity = 256;
 t.message(call(4,"tools/call",{{"name","long_both"},{"arguments",{{key_256,"SECRET_INSTANCE"}}}}));
 auto fallback = t.next();
 REQUIRE(fallback.contains("result"));
 CHECK_FALSE(fallback.contains("error"));
 CHECK(fallback["result"]["isError"] == true);
 CHECK(fallback["result"]["content"][0]["text"] == "Tool arguments do not match schema");
 CHECK(fallback.dump().size() <= t.frame_capacity);
 CHECK(fallback.dump().find("SECRET_INSTANCE") == std::string::npos);
 CHECK(fallback.dump().find(key_256) == std::string::npos);

 // Valid 241-byte pointer that would exceed tight frame_capacity is caught by frame_fits.
 t.message(call(5,"tools/call",{{"name","long_schema"},{"arguments",{{key_240,"SECRET_INSTANCE"}}}}));
 auto frame_capped = t.next();
 REQUIRE(frame_capped.contains("result"));
 CHECK_FALSE(frame_capped.contains("error"));
 CHECK(frame_capped["result"]["isError"] == true);
 CHECK(frame_capped["result"]["content"][0]["text"] == "Tool output rejected");
 CHECK(frame_capped.dump().size() <= t.frame_capacity);
 CHECK(frame_capped.dump().find("SECRET_INSTANCE") == std::string::npos);

 CHECK(count == 0);
 s.stop(); REQUIRE(s.wait());
}

TEST_CASE("M1.tools.schema_error_filter_output", "[M1][tools]") {
 transport t;
 std::atomic<int> mode = 0;
 std::mutex seen_mutex;
 std::string seen_op, seen_text;
 synapse::server_options options;
 options.filter_output = [&](std::string_view op, std::string_view text, const synapse::request_context&)
     -> std::expected<std::string, synapse::handler_error> {
  {
   std::lock_guard l(seen_mutex);
   seen_op = std::string(op);
   seen_text = std::string(text);
  }
  if (mode.load() == 1) return std::unexpected(synapse::handler_error{"private-filter-reason"});
  std::string out(text);
  if (auto pos = out.find("/count"); pos != std::string::npos) out.replace(pos, 6, "[redacted]");
  return out;
 };
 synapse::server s(t, {}, options);
 REQUIRE(s.register_tool({"typed","Typed",{{"type","object"},{"properties",{{"count",{{"type","integer"}}}}}}},
  [](const json&, const synapse::request_context&) -> std::expected<synapse::tool_result,synapse::handler_error> {
   return synapse::tool_result::from_text("ok");
  }));
 REQUIRE(s.start()); ready(t);

 t.message(call(1,"tools/call",{{"name","typed"},{"arguments",{{"count","SECRET_INSTANCE"}}}}));
 auto redacted = t.next();
 REQUIRE(redacted.contains("result"));
 CHECK(redacted["result"]["isError"] == true);
 CHECK(redacted["result"]["content"][0]["text"] == "Tool arguments do not match schema (instance: [redacted], schema: /properties/count/type)");
 CHECK(redacted.dump().find("SECRET_INSTANCE") == std::string::npos);
 {
  std::lock_guard l(seen_mutex);
  CHECK(seen_op == "tools/call");
  CHECK(seen_text == "Tool arguments do not match schema (instance: /count, schema: /properties/count/type)");
 }

 mode = 1;
 t.message(call(2,"tools/call",{{"name","typed"},{"arguments",{{"count","SECRET_INSTANCE"}}}}));
 auto rejected = t.next();
 REQUIRE(rejected.contains("result"));
 CHECK(rejected["result"]["isError"] == true);
 CHECK(rejected["result"]["content"][0]["text"] == "Tool output rejected");
 CHECK(rejected.dump().find("private-filter-reason") == std::string::npos);
 CHECK(rejected.dump().find("SECRET_INSTANCE") == std::string::npos);

 s.stop(); REQUIRE(s.wait());
}

TEST_CASE("M1.tools.list_rejects_cursor", "[M1][tools]") {
 transport t; synapse::server s(t);
 REQUIRE(s.register_tool({"echo","Echo",{{"type","object"}}},
  [](const json&, const synapse::request_context&) -> std::expected<synapse::tool_result,synapse::handler_error> {
   return synapse::tool_result::from_text("ok");
  }));
 REQUIRE(s.start()); ready(t);

 // Missing params and empty params object continue to succeed.
 t.message({{"jsonrpc","2.0"},{"id",100},{"method","tools/list"}});
 auto absent = t.next();
 REQUIRE(absent.contains("result"));
 CHECK_FALSE(absent.contains("error"));
 CHECK(absent["result"]["tools"].size() == 1);

 t.message(call(101,"tools/list",json::object()));
 auto empty_obj = t.next();
 REQUIRE(empty_obj.contains("result"));
 CHECK_FALSE(empty_obj.contains("error"));
 CHECK(empty_obj["result"]["tools"].size() == 1);

 int id = 102;
 for (const auto& cursor : std::vector<json>{"unknown", "", nullptr, 42, true, json::object(), json::array()}) {
  INFO("tools/list cursor=" << cursor.dump());
  t.message(call(id++,"tools/list",{{"cursor",cursor}}));
  auto rejected = t.next();
  CHECK(rejected.contains("error"));
  if (rejected.contains("error")) CHECK(rejected["error"]["code"] == -32602);
 }
 s.stop(); REQUIRE(s.wait());
}

TEST_CASE("v040.tools.shared_schema_catalog_and_lifetime", "[v040][tools][schema_catalog]") {
 transport t;
 std::atomic<int> create_calls{0}, update_calls{0}, plain_calls{0};
 synapse::server s(t);

 {
  synapse::schema_catalog catalog{
   {"https://example.invalid/limits", json{
    {"$id", "https://example.invalid/limits"},
    {"$defs", {
     {"positive_int", {{"type", "integer"}, {"minimum", 1}}}
    }}
   }},
   {"https://example.invalid/common", json{
    {"$id", "https://example.invalid/common"},
    {"$defs", {
     {"item_id", {{"type", "string"}, {"pattern", "^[a-z][a-z0-9_-]{2,15}$"}}},
     {"quota", {
      {"type", "object"},
      {"properties", {
       {"limit", {{"$ref", "https://example.invalid/limits#/$defs/positive_int"}}}
      }},
      {"required", json::array({"limit"})},
      {"additionalProperties", false}
     }}
    }}
   }}
  };

  synapse::tool create_desc{
   "create_item",
   "Create item using shared catalog",
   json{
    {"type", "object"},
    {"properties", {
     {"id", {{"$ref", "https://example.invalid/common#/$defs/item_id"}}},
     {"quota", {{"$ref", "https://example.invalid/common#/$defs/quota"}}}
    }},
    {"required", json::array({"id", "quota"})},
    {"additionalProperties", false}
   }
  };
  synapse::tool update_desc{
   "update_item",
   "Update item using shared catalog",
   json{
    {"type", "object"},
    {"properties", {
     {"id", {{"$ref", "https://example.invalid/common#/$defs/item_id"}}},
     {"retries", {{"$ref", "https://example.invalid/limits#/$defs/positive_int"}}}
    }},
    {"required", json::array({"id", "retries"})},
    {"additionalProperties", false}
   }
  };

  REQUIRE(s.register_tool(create_desc, [&](const json& args, const synapse::request_context&) -> std::expected<synapse::tool_result, synapse::handler_error> {
   ++create_calls;
   return synapse::tool_result::from_text(args.at("id").get<std::string>());
  }, catalog));
  REQUIRE(s.register_tool(update_desc, [&](const json& args, const synapse::request_context&) -> std::expected<synapse::tool_result, synapse::handler_error> {
   ++update_calls;
   return synapse::tool_result::from_text(args.at("id").get<std::string>());
  }, catalog));

  // Mutate and clear caller catalog immediately after registration; compiled
  // validators must own all resolved definitions with zero dangling references.
  for (auto& entry : catalog) {
   entry.second = json{{"type", "null"}, {"const", false}};
  }
  catalog.clear();
 }

 // Existing 2-arg overload coexists cleanly with catalog-backed tools.
 REQUIRE(s.register_tool({"plain", "No catalog", {{"type", "object"}, {"additionalProperties", false}}},
  [&](const json&, const synapse::request_context&) -> std::expected<synapse::tool_result, synapse::handler_error> {
   ++plain_calls;
   return synapse::tool_result::from_text("plain_ok");
  }));

 REQUIRE(s.start());
 ready(t);

 t.message(call(1, "tools/call", {{"name", "create_item"}, {"arguments", {{"id", "item_01"}, {"quota", {{"limit", 5}}}}}}));
 auto create_ok = t.next();
 REQUIRE(create_ok.contains("result"));
 CHECK_FALSE(create_ok["result"].contains("isError"));
 CHECK(create_ok["result"]["content"][0]["text"] == "item_01");

 t.message(call(2, "tools/call", {{"name", "update_item"}, {"arguments", {{"id", "item_02"}, {"retries", 3}}}}));
 auto update_ok = t.next();
 REQUIRE(update_ok.contains("result"));
 CHECK_FALSE(update_ok["result"].contains("isError"));
 CHECK(update_ok["result"]["content"][0]["text"] == "item_02");

 t.message(call(3, "tools/call", {{"name", "plain"}, {"arguments", json::object()}}));
 auto plain_ok = t.next();
 REQUIRE(plain_ok.contains("result"));
 CHECK(plain_ok["result"]["content"][0]["text"] == "plain_ok");

 // Invalid nested $ref across catalog schemas reports sanitized pointers and hides raw secrets.
 t.message(call(4, "tools/call", {{"name", "create_item"}, {"arguments", {{"id", "item_01"}, {"quota", {{"limit", "SECRET_LIMIT"}}}}}}));
 auto nested_fail = t.next();
 REQUIRE(nested_fail.contains("result"));
 CHECK_FALSE(nested_fail.contains("error"));
 CHECK(nested_fail["result"]["isError"] == true);
 const auto nested_text = nested_fail["result"]["content"][0]["text"].get<std::string>();
 CHECK(nested_text.find("instance: /quota/limit") != std::string::npos);
 CHECK(nested_text.find("schema: /$defs/positive_int/type") != std::string::npos);
 CHECK(nested_fail.dump().find("SECRET_LIMIT") == std::string::npos);

 t.message(call(5, "tools/call", {{"name", "update_item"}, {"arguments", {{"id", "BAD_SECRET_ID"}, {"retries", 2}}}}));
 auto pattern_fail = t.next();
 REQUIRE(pattern_fail.contains("result"));
 CHECK_FALSE(pattern_fail.contains("error"));
 CHECK(pattern_fail["result"]["isError"] == true);
 const auto pattern_text = pattern_fail["result"]["content"][0]["text"].get<std::string>();
 CHECK(pattern_text.find("instance: /id") != std::string::npos);
 CHECK(pattern_text.find("schema: /$defs/item_id") != std::string::npos);
 CHECK(pattern_fail.dump().find("BAD_SECRET_ID") == std::string::npos);

 CHECK(create_calls == 1);
 CHECK(update_calls == 1);
 CHECK(plain_calls == 1);

 s.stop();
 REQUIRE(s.wait());
}

TEST_CASE("v040.tools.schema_catalog_error_cases", "[v040][tools][schema_catalog]") {
 transport t;
 std::atomic<int> healthy_calls{0};
 synapse::server s(t);
 auto noop = [&](const json&, const synapse::request_context&) -> std::expected<synapse::tool_result, synapse::handler_error> {
  return synapse::tool_result::from_text("ok");
 };

 // Register one valid baseline tool; failed registrations must leave it intact.
 REQUIRE(s.register_tool({"healthy", "Healthy", {{"type", "object"}, {"additionalProperties", false}}},
  [&](const json&, const synapse::request_context&) -> std::expected<synapse::tool_result, synapse::handler_error> {
   ++healthy_calls;
   return synapse::tool_result::from_text("healthy_ok");
  }));

 // 1. Unresolved $ref.
 {
  auto res = s.register_tool(
   {"unresolved", "Missing ref", {{"type", "object"}, {"properties", {{"x", {{"$ref", "https://example.invalid/missing"}}}}}}},
   noop, synapse::schema_catalog{});
  REQUIRE_FALSE(res);
  CHECK(res.error().code == synapse::sdk_errc::invalid_schema);
 }

 // 2. Unsupported required $vocabulary (inline and via referenced dialect).
 {
  auto inline_vocab = s.register_tool(
   {"bad_vocab_inline", "Bad vocab", {
    {"type", "object"},
    {"$vocabulary", {{"https://example.invalid/unknown-vocab", true}}}
   }},
   noop, synapse::schema_catalog{});
  REQUIRE_FALSE(inline_vocab);
  CHECK(inline_vocab.error().code == synapse::sdk_errc::invalid_schema);

  const std::string custom_dialect = "https://example.invalid/meta-bad";
  synapse::schema_catalog bad_dialect_catalog{
   {custom_dialect, json{
    {"$schema", "https://json-schema.org/draft/2020-12/schema"},
    {"$id", custom_dialect},
    {"$vocabulary", {
     {"https://json-schema.org/draft/2020-12/vocab/core", true},
     {"https://example.invalid/unsupported-vocab", true}
    }}
   }}
  };
  auto dialect_vocab = s.register_tool(
   {"bad_vocab_dialect", "Bad dialect", {{"$schema", custom_dialect}, {"type", "object"}}},
   noop, bad_dialect_catalog);
  REQUIRE_FALSE(dialect_vocab);
  CHECK(dialect_vocab.error().code == synapse::sdk_errc::invalid_schema);
 }

 // 3. Invalid / non-representable catalog schemas.
 {
  const std::vector<json> bad_schemas{
   json{{"type", 42}},
   json{{"const", std::numeric_limits<double>::quiet_NaN()}},
   json{{"const", std::numeric_limits<double>::infinity()}},
   json{{"const", json::binary({1, 2, 3})}},
   json{{"const", std::string(1, static_cast<char>(0xFF))}}
  };
  int idx = 0;
  for (const auto& bad : bad_schemas) {
   synapse::schema_catalog bad_catalog{{"https://example.invalid/bad", bad}};
   auto res = s.register_tool(
    {"bad_cat_" + std::to_string(idx++), "Bad catalog entry", {
     {"type", "object"},
     {"properties", {{"x", {{"$ref", "https://example.invalid/bad"}}}}}
    }},
    noop, bad_catalog);
   REQUIRE_FALSE(res);
   CHECK(res.error().code == synapse::sdk_errc::invalid_schema);
  }
 }

 // 4. Duplicate / conflicting $id (tool vs catalog AND two catalog entries).
 {
  synapse::schema_catalog dup_with_root{
   {"https://example.invalid/ext", json{
    {"$id", "https://example.invalid/shared"},
    {"type", "string"}
   }}
  };
  auto res1 = s.register_tool(
   {"dup_root", "Conflicting root $id", {
    {"$id", "https://example.invalid/shared"},
    {"type", "object"},
    {"properties", {{"x", {{"$ref", "https://example.invalid/ext"}}}}}
   }},
   noop, dup_with_root);
  REQUIRE_FALSE(res1);
  CHECK(res1.error().code == synapse::sdk_errc::invalid_schema);

  synapse::schema_catalog dup_between_entries{
   {"https://example.invalid/a", json{{"$id", "https://example.invalid/conflict"}, {"type", "string"}}},
   {"https://example.invalid/b", json{{"$id", "https://example.invalid/conflict"}, {"type", "integer"}}}
  };
  auto res2 = s.register_tool(
   {"dup_entries", "Conflicting catalog $id", {
    {"type", "object"},
    {"properties", {
     {"a", {{"$ref", "https://example.invalid/a"}}},
     {"b", {{"$ref", "https://example.invalid/b"}}}
    }}
   }},
   noop, dup_between_entries);
  REQUIRE_FALSE(res2);
  CHECK(res2.error().code == synapse::sdk_errc::invalid_schema);
 }

 // 5. Registering with catalog after start() succeeds while running (ADR-007), and fails after stop().
 REQUIRE(s.start());
 {
  synapse::schema_catalog valid_catalog{
   {"https://example.invalid/late", json{{"type", "string"}}}
  };
  auto late = s.register_tool(
   {"late_catalog_tool", "Late", {{"type", "object"}, {"properties", {{"x", {{"$ref", "https://example.invalid/late"}}}}}}},
   noop, valid_catalog);
  REQUIRE(late.has_value());
  REQUIRE(s.unregister_tool("late_catalog_tool").has_value());
 }

 // Verify only the original healthy tool is registered and works.
 ready(t);
 t.message(call(1, "tools/list"));
 auto list = t.next();
 REQUIRE(list["result"]["tools"].size() == 1);
 CHECK(list["result"]["tools"][0]["name"] == "healthy");

 t.message(call(2, "tools/call", {{"name", "healthy"}, {"arguments", json::object()}}));
 auto ok = t.next();
 REQUIRE(ok.contains("result"));
 CHECK(ok["result"]["content"][0]["text"] == "healthy_ok");
 CHECK(healthy_calls == 1);

 s.stop();
 REQUIRE(s.wait());
 {
  synapse::schema_catalog valid_catalog{
   {"https://example.invalid/late", json{{"type", "string"}}}
  };
  auto after_stop = s.register_tool(
   {"after_stop_catalog_tool", "AfterStop", {{"type", "object"}, {"properties", {{"x", {{"$ref", "https://example.invalid/late"}}}}}}},
   noop, valid_catalog);
  REQUIRE_FALSE(after_stop);
  CHECK(after_stop.error().code == synapse::sdk_errc::invalid_state);
 }
}

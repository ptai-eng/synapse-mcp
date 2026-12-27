#include <synapse/server.hpp>
#include <synapse/detail/uri.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <condition_variable>
#include <random>
#include <string_view>
#include <thread>
using json = nlohmann::json;
namespace {
struct transport {
 std::function<void(const json&)> message; std::function<void(synapse::close_reason)> closed;
 std::mutex mutex; std::condition_variable changed; std::vector<json> output; std::atomic<bool> stopped{false};
 std::expected<void,synapse::sdk_error> start(decltype(message) m, decltype(closed) c) { message=std::move(m); closed=std::move(c); return {}; }
 std::expected<void,synapse::sdk_error> send(const json& j) { std::lock_guard l(mutex); output.push_back(j); changed.notify_all(); return {}; }
 void stop() noexcept { if(!stopped.exchange(true) && closed) closed(synapse::close_reason::requested_stop); }
 std::expected<void,synapse::sdk_error> wait() { return {}; }
 std::expected<bool,synapse::sdk_error> wait_for(std::chrono::milliseconds) { return true; }
 json request(int id, const char* method, json params=json::object()) {
  message({{"jsonrpc","2.0"},{"id",id},{"method",method},{"params",std::move(params)}});
  std::unique_lock l(mutex); if(!changed.wait_for(l,std::chrono::seconds(3),[&]{return !output.empty();})) return nullptr;
  auto j=output.front(); output.erase(output.begin()); return j;
 }
 void ready() { auto j=request(0,"initialize",{{"protocolVersion","2025-11-25"},{"capabilities",json::object()},{"clientInfo",{{"name","test"},{"version","1"}}}}); REQUIRE(j.contains("result")); CHECK(j["result"]["capabilities"]["resources"]==json::object()); message({{"jsonrpc","2.0"},{"method","notifications/initialized"}}); }
};
}
TEST_CASE("M1.resources.text_snapshot", "[M1][resources]") {
 transport t; std::atomic<int> calls{0}; std::atomic<bool> worker{false}, operation_ok{true}; int mode=0; auto owner=std::this_thread::get_id();
 synapse::server_options options;
 options.filter_output=[&](std::string_view op,std::string_view text,const synapse::request_context&) -> std::expected<std::string,synapse::handler_error> {
  if (op != "resources/read") operation_ok = false;
  worker = std::this_thread::get_id() != owner;
  if(mode==3) return std::unexpected(synapse::handler_error{"private filter"});
  return text=="secret" ? std::string("redacted") : std::string(text);
 };
 synapse::server s(t,{},options);
 auto handler=[&](const synapse::request_context&) -> std::expected<synapse::resource_result,synapse::handler_error> {
  ++calls; if(mode==1) return std::unexpected(synapse::handler_error{"private handler"});
  if(mode==2) throw std::runtime_error("private exception");
  if(mode==4) return synapse::resource_result::from_text(std::string("bad\x1b"));
  return synapse::resource_result::from_text("secret");
 };
 REQUIRE(s.register_resource({"app://status","Status","A snapshot","text/plain"},handler));
 REQUIRE(s.register_resource({"app://plain","Plain","",std::nullopt},handler));
 CHECK_FALSE(s.register_resource({"app://status","Duplicate","",std::nullopt},handler));
 CHECK_FALSE(s.register_resource({"","Bad","",std::nullopt},handler));
 CHECK_FALSE(s.register_resource({"app://bad","Bad","",std::string{}},handler));
 REQUIRE(s.start());
 REQUIRE(s.register_resource({"app://late","Late","",std::nullopt},handler));
 REQUIRE(s.unregister_resource("app://late"));
 t.ready();
 auto list=t.request(1,"resources/list"); REQUIRE(list["result"]["resources"].size()==2);
 auto entries=list["result"]["resources"]; CHECK(entries[0]["uri"]=="app://plain"); CHECK_FALSE(entries[0].contains("mimeType"));
 CHECK(entries[1]["uri"]=="app://status"); CHECK(entries[1]["name"]=="Status"); CHECK(entries[1]["description"]=="A snapshot"); CHECK(entries[1]["mimeType"]=="text/plain");
 auto templates=t.request(2,"resources/templates/list"); REQUIRE(templates.contains("result")); CHECK(templates["result"]["resourceTemplates"]==json::array());
 auto read=t.request(3,"resources/read",{{"uri","app://status"}}); REQUIRE(read["result"]["contents"].size()==1); CHECK(read["result"]["contents"][0]==json{{"uri","app://status"},{"mimeType","text/plain"},{"text","redacted"}}); CHECK(worker); CHECK(operation_ok);
 auto plain=t.request(4,"resources/read",{{"uri","app://plain"}}); CHECK_FALSE(plain["result"]["contents"][0].contains("mimeType"));
 CHECK(t.request(5,"resources/read")["error"]["code"]==-32602); CHECK(t.request(6,"resources/read",{{"uri",42}})["error"]["code"]==-32602);
 CHECK(t.request(7,"resources/read",{{"uri","app://unknown"}})["error"]["code"]==-32002); CHECK(calls==2);
 CHECK(t.request(8,"resources/templates/list",{{"cursor",42}})["error"]["code"]==-32602);
 CHECK(t.request(9,"resources/list",{{"cursor",42}})["error"]["code"]==-32602);
 CHECK(t.request(20,"resources/subscribe",{{"uri","app://status"}})["error"]["code"]==-32601);
 for(mode=1;mode<=4;++mode) { auto err=t.request(10+mode,"resources/read",{{"uri","app://status"}}); CHECK(err["error"]["code"]==-32603); CHECK(err.dump().find("private")==std::string::npos); CHECK(err.dump().find("bad")==std::string::npos); }
 s.stop(); REQUIRE(s.wait());
 CHECK_FALSE(s.register_resource({"app://after-stop","After","",std::nullopt},handler));
}

TEST_CASE("M1.resources.list_rejects_cursor", "[M1][resources]") {
 transport t; synapse::server s(t);
 auto handler=[&](const synapse::request_context&) -> std::expected<synapse::resource_result,synapse::handler_error> {
  return synapse::resource_result::from_text("ok");
 };
 REQUIRE(s.register_resource({"app://status","Status","",std::nullopt},handler));
 REQUIRE(s.start()); t.ready();

 // Missing params and empty params object continue to succeed.
 int id = 100;
 for (const char* method : {"resources/list", "resources/templates/list"}) {
  t.message({{"jsonrpc","2.0"},{"id",id++},{"method",method}});
  std::unique_lock l(t.mutex);
  REQUIRE(t.changed.wait_for(l, std::chrono::seconds(3), [&]{ return !t.output.empty(); }));
  auto absent = t.output.front(); t.output.erase(t.output.begin());
  l.unlock();
  REQUIRE(absent.contains("result"));
  CHECK_FALSE(absent.contains("error"));

  auto empty_obj = t.request(id++, method, json::object());
  REQUIRE(empty_obj.contains("result"));
  CHECK_FALSE(empty_obj.contains("error"));

  for (const auto& cursor : std::vector<json>{"unknown", "", nullptr, 42, true, json::object(), json::array()}) {
   INFO(method << " cursor=" << cursor.dump());
   auto rejected = t.request(id++, method, {{"cursor", cursor}});
   CHECK(rejected.contains("error"));
   if (rejected.contains("error")) CHECK(rejected["error"]["code"] == -32602);
  }
 }
 s.stop(); REQUIRE(s.wait());
}

TEST_CASE("M1.resources.uri_syntax", "[M1][resources]") {
 transport t; std::atomic<int> calls{0}; synapse::server s(t);
 auto handler=[&](const synapse::request_context&) -> std::expected<synapse::resource_result,synapse::handler_error> {
  ++calls; return synapse::resource_result::from_text("ok");
 };
 const std::vector<std::string> invalid={"relative/path",":missing-scheme","1app://status","app://bad path",
  "app://bad\npath","app://bad%ZZ","app://bad%2","app://bad\\path","app://[bad]","app://host:abc/path",
  "app://host/path#one#two","app://host/\xc3\xa9","app://user@@host/path","app://[::1]suffix/path",
  "app://[1:2:3:4:5:6:7]/path","app://[1:2:3:4:5:6:7:8:9]/path","app://[1::2::3]/path",
  "app://[:::]/path","app://[::ffff:192.0.2.999]/path","app://[::ffff:192.00.2.1]/path",
  "app://[v1.]/path","app://[vZ.address]/path","app://[v1.a%20]/path","app:path?x=%GG",
  "app:path#%","app://user%GG@host/","app://host/{}"};
 for(const auto& uri:invalid) {
  INFO(uri); CHECK_FALSE(s.register_resource({uri,"Invalid","",std::nullopt},handler));
 }
 const std::vector<std::string> valid={"app://status","custom+v1:item%20name?x=%2F#part",
  "urn:example:status","file:///tmp/a%20b","app://user:pass@[::1]:80/a?b/c?d#e/f?g",
  "app://[v1.fe80]/status","app:/status","app:","app://host:/path","app://[::]/",
  "app://[1:2:3:4:5:6:7:8]/","app://[::ffff:192.0.2.1]/","app://[1:2:3:4:5:6:192.0.2.1]/",
  "app://user%40name@host/%00?x=%FF#%23","custom:opaque:identity","app:///empty-authority"};
 for(const auto& uri:valid) { INFO(uri); REQUIRE(s.register_resource({uri,"Valid","",std::nullopt},handler)); }
 REQUIRE(s.start()); t.ready(); int id=1;
 for(const auto& uri:invalid) {
  INFO(uri); const auto reply=t.request(id++,"resources/read",{{"uri",uri}});
  REQUIRE(reply.contains("error")); CHECK(reply["error"]["code"]==-32602);
 }
 CHECK(calls==0);
 for(const auto& uri:valid) {
  INFO(uri); const auto reply=t.request(id++,"resources/read",{{"uri",uri}});
  REQUIRE(reply.contains("result")); CHECK(reply["result"]["contents"][0]["uri"]==uri);
 }
 CHECK(calls == static_cast<int>(valid.size()));
 CHECK(t.request(id++,"resources/read",{{"uri","custom:unknown%20item"}})["error"]["code"]==-32002);
 s.stop(); REQUIRE(s.wait());
}

TEST_CASE("v040.resources.detail_uri_seam_and_properties", "[v040][resources][uri]") {
 using synapse::detail::valid_resource_uri;

 CHECK_FALSE(valid_resource_uri(""));
 CHECK_FALSE(valid_resource_uri(":"));
 CHECK(valid_resource_uri("a:"));
 CHECK(valid_resource_uri("Z0+.-:"));
 CHECK(valid_resource_uri("app://[::ffff:255.255.255.255]:65535/p%aF?q=%00#f%FF"));
 CHECK(valid_resource_uri("app://[v0.a:b!$&'()*+,;=]/x"));
 CHECK_FALSE(valid_resource_uri("app://[::ffff:256.0.0.1]/"));
 CHECK_FALSE(valid_resource_uri("app://[::ffff:00.0.0.1]/"));
 CHECK_FALSE(valid_resource_uri("app://[v1.a%20]/"));
 CHECK_FALSE(valid_resource_uri(std::string_view("app://a\0b", 9)));
 CHECK_FALSE(valid_resource_uri("app://[" + std::string(1000, ':') + "]/"));
 CHECK_FALSE(valid_resource_uri("app://[" + std::string(200, '1') + "]/"));

 std::mt19937_64 rng(0x5EED040ULL);
 const std::string_view alphabet =
  "abcXYZ019+-.:/?#@[]%!$&'()*+,;=_~ \t\r\n\\<>\"{}|^`\x00\x1b\x7f\x80\xff";
 const std::vector<std::string> prefixes = {
  "", "app://", "urn:", "custom+1://user@", "app://[", "app://[::1]:", "file:///"
 };

 for (int trial = 0; trial < 2000; ++trial) {
  std::string candidate = prefixes[rng() % prefixes.size()];
  const std::size_t extra_len = rng() % 48;
  for (std::size_t i = 0; i < extra_len; ++i) {
   candidate.push_back(alphabet[rng() % alphabet.size()]);
  }
  const bool ok = valid_resource_uri(candidate);
  CHECK(valid_resource_uri(candidate) == ok);
  if (ok) {
   REQUIRE(!candidate.empty());
   const auto colon = candidate.find(':');
   REQUIRE(colon != std::string::npos);
   REQUIRE(colon >= 1);
   std::size_t hashes = 0;
   for (std::size_t i = 0; i < candidate.size(); ++i) {
    const unsigned char b = static_cast<unsigned char>(candidate[i]);
    CHECK(b > 0x20u);
    CHECK(b < 0x7Fu);
    if (candidate[i] == '#') ++hashes;
    if (candidate[i] == '%') {
     REQUIRE(candidate.size() - i >= 3);
    }
   }
   CHECK(hashes <= 1);
   CHECK_FALSE(valid_resource_uri(candidate + " "));
   CHECK_FALSE(valid_resource_uri(candidate + "\n"));
   CHECK_FALSE(valid_resource_uri(candidate + "%2"));
   CHECK_FALSE(valid_resource_uri(candidate + "%ZZ"));
   CHECK_FALSE(valid_resource_uri(candidate + std::string(1, '\0')));
   CHECK_FALSE(valid_resource_uri(candidate + std::string(1, static_cast<char>(0x80))));
  }
 }
}

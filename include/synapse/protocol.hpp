#pragma once

#include <map>
#include <string>
#include <vector>
#include <optional>
#include <variant>
#include <type_traits>
#include <cstdint>
#include <cstddef>
#include <utility>
#include <nlohmann/json.hpp>

namespace synapse {

// JSON-RPC 2.0 Error Codes
enum class error_code : int {
    parse_error = -32700,
    invalid_request = -32600,
    method_not_found = -32601,
    invalid_params = -32602,
    internal_error = -32603,
    // Server errors are -32000 to -32099
};

// JSON-RPC 2.0 Error Object
struct error {
    int code = 0;
    std::string message;
    std::optional<nlohmann::json> data;

    error() = default;

    error(int c, std::string msg, std::optional<nlohmann::json> d = std::nullopt)
        : code(c), message(std::move(msg)), data(std::move(d)) {}

    error(error_code c, std::string msg, std::optional<nlohmann::json> d = std::nullopt)
        : code(static_cast<int>(c)), message(std::move(msg)), data(std::move(d)) {}
};

inline void to_json(nlohmann::json& j, const error& e) {
    j = nlohmann::json{{"code", e.code}, {"message", e.message}};
    if (e.data.has_value()) {
        j["data"] = *e.data;
    }
}

inline void from_json(const nlohmann::json& j, error& e) {
    j.at("code").get_to(e.code);
    j.at("message").get_to(e.message);
    if (j.contains("data")) {
        e.data = j.at("data");
    } else {
        e.data.reset();
    }
}

// JSON-RPC Request/Response IDs can be string, integer, or null
using json_rpc_id = std::variant<std::string, std::int64_t, std::uint64_t, std::nullptr_t>;

namespace detail {

inline json_rpc_id read_json_rpc_id(const nlohmann::json& value) {
    // nlohmann considers unsigned numbers integers too: test unsigned first.
    if (value.is_number_unsigned()) {
        return value.get<std::uint64_t>();
    }
    if (value.is_number_integer()) {
        return value.get<std::int64_t>();
    }
    if (value.is_string()) {
        return value.get<std::string>();
    }
    return nullptr;
}

} // namespace detail

// Base JSON-RPC Message
struct message {
    std::string jsonrpc = "2.0";
};

// JSON-RPC 2.0 Request Object
struct request : message {
    json_rpc_id id;
    std::string method;
    std::optional<nlohmann::json> params;
};

inline void to_json(nlohmann::json& j, const request& r) {
    j = nlohmann::json{{"jsonrpc", r.jsonrpc}, {"method", r.method}};
    std::visit([&j](auto&& arg) {
        using T = std::decay_t<decltype(arg)>;
        if constexpr (std::is_same_v<T, std::nullptr_t>) {
            j["id"] = nullptr;
        } else {
            j["id"] = arg;
        }
    }, r.id);
    if (r.params.has_value()) {
        j["params"] = *r.params;
    }
}

inline void from_json(const nlohmann::json& j, request& r) {
    j.at("jsonrpc").get_to(r.jsonrpc);
    j.at("method").get_to(r.method);
    r.id = detail::read_json_rpc_id(j.at("id"));
    if (j.contains("params")) {
        r.params = j.at("params");
    } else {
        r.params.reset();
    }
}

// JSON-RPC 2.0 Notification Object
struct notification : message {
    std::string method;
    std::optional<nlohmann::json> params;
};

inline void to_json(nlohmann::json& j, const notification& n) {
    j = nlohmann::json{{"jsonrpc", n.jsonrpc}, {"method", n.method}};
    if (n.params.has_value()) {
        j["params"] = *n.params;
    }
}

inline void from_json(const nlohmann::json& j, notification& n) {
    j.at("jsonrpc").get_to(n.jsonrpc);
    j.at("method").get_to(n.method);
    if (j.contains("params")) {
        n.params = j.at("params");
    } else {
        n.params.reset();
    }
}

// JSON-RPC 2.0 Response Object
struct response : message {
    json_rpc_id id;
    std::optional<nlohmann::json> result;
    std::optional<error> err;
};

using incoming_message = std::variant<request, notification, response>;

inline void to_json(nlohmann::json& j, const response& r) {
    j = nlohmann::json{{"jsonrpc", r.jsonrpc}};
    std::visit([&j](auto&& arg) {
        using T = std::decay_t<decltype(arg)>;
        if constexpr (std::is_same_v<T, std::nullptr_t>) {
            j["id"] = nullptr;
        } else {
            j["id"] = arg;
        }
    }, r.id);

    if (r.err.has_value()) {
        j["error"] = *r.err;
    } else if (r.result.has_value()) {
        j["result"] = *r.result;
    } else {
        // According to JSON-RPC 2.0, either result or error must be included.
        // A result of null is valid if it's the intended output.
        j["result"] = nullptr;
    }
}

inline void from_json(const nlohmann::json& j, response& r) {
    j.at("jsonrpc").get_to(r.jsonrpc);
    r.id = detail::read_json_rpc_id(j.at("id"));
    r.err.reset();
    r.result.reset();
    if (j.contains("error")) {
        r.err = j.at("error").get<error>();
    } else if (j.contains("result")) {
        r.result = j.at("result");
    }
}

// MCP Specific Types (Common)
using schema = nlohmann::json;
using schema_catalog = std::map<std::string, nlohmann::json>;

enum class role {
    user,
    assistant
};

inline void to_json(nlohmann::json& j, role r) {
    j = (r == role::user ? "user" : "assistant");
}

inline void from_json(const nlohmann::json& j, role& r) {
    const auto value = j.get<std::string>();
    if (value == "user") {
        r = role::user;
    } else if (value == "assistant") {
        r = role::assistant;
    } else {
        throw nlohmann::json::other_error::create(501, "Invalid MCP role", &j);
    }
}

enum class icon_theme {
    light,
    dark
};

inline void to_json(nlohmann::json& j, icon_theme theme) {
    j = (theme == icon_theme::light ? "light" : "dark");
}

inline void from_json(const nlohmann::json& j, icon_theme& theme) {
    const auto value = j.get<std::string>();
    if (value == "light") {
        theme = icon_theme::light;
    } else if (value == "dark") {
        theme = icon_theme::dark;
    } else {
        throw nlohmann::json::other_error::create(501, "Invalid MCP icon theme", &j);
    }
}

struct icon {
    std::string src;
    std::optional<std::string> mimeType = std::nullopt;
    std::vector<std::string> sizes = {}; // NOLINT(readability-redundant-member-init)
    std::optional<icon_theme> theme = std::nullopt;
};

inline void to_json(nlohmann::json& j, const icon& value) {
    j = nlohmann::json{{"src", value.src}};
    if (value.mimeType.has_value()) {
        j["mimeType"] = *value.mimeType;
    }
    if (!value.sizes.empty()) {
        j["sizes"] = value.sizes;
    }
    if (value.theme.has_value()) {
        j["theme"] = *value.theme;
    }
}

inline void from_json(const nlohmann::json& j, icon& value) {
    j.at("src").get_to(value.src);
    if (j.contains("mimeType")) {
        value.mimeType = j.at("mimeType").get<std::string>();
    } else {
        value.mimeType.reset();
    }
    if (j.contains("sizes")) {
        j.at("sizes").get_to(value.sizes);
    } else {
        value.sizes.clear();
    }
    if (j.contains("theme")) {
        value.theme = j.at("theme").get<icon_theme>();
    } else {
        value.theme.reset();
    }
}

struct content_annotations {
    std::vector<role> audience = {}; // NOLINT(readability-redundant-member-init)
    std::optional<double> priority = std::nullopt;
    std::optional<std::string> lastModified = std::nullopt;
};

inline void to_json(nlohmann::json& j, const content_annotations& value) {
    j = nlohmann::json::object();
    if (!value.audience.empty()) {
        j["audience"] = value.audience;
    }
    if (value.priority.has_value()) {
        j["priority"] = *value.priority;
    }
    if (value.lastModified.has_value()) {
        j["lastModified"] = *value.lastModified;
    }
}

inline void from_json(const nlohmann::json& j, content_annotations& value) {
    if (j.contains("audience")) {
        j.at("audience").get_to(value.audience);
    } else {
        value.audience.clear();
    }
    if (j.contains("priority")) {
        value.priority = j.at("priority").get<double>();
    } else {
        value.priority.reset();
    }
    if (j.contains("lastModified")) {
        value.lastModified = j.at("lastModified").get<std::string>();
    } else {
        value.lastModified.reset();
    }
}

struct tool_annotations {
    std::optional<std::string> title = std::nullopt;
    std::optional<bool> readOnlyHint = std::nullopt;
    std::optional<bool> destructiveHint = std::nullopt;
    std::optional<bool> idempotentHint = std::nullopt;
    std::optional<bool> openWorldHint = std::nullopt;
};

inline void to_json(nlohmann::json& j, const tool_annotations& value) {
    j = nlohmann::json::object();
    if (value.title.has_value()) {
        j["title"] = *value.title;
    }
    if (value.readOnlyHint.has_value()) {
        j["readOnlyHint"] = *value.readOnlyHint;
    }
    if (value.destructiveHint.has_value()) {
        j["destructiveHint"] = *value.destructiveHint;
    }
    if (value.idempotentHint.has_value()) {
        j["idempotentHint"] = *value.idempotentHint;
    }
    if (value.openWorldHint.has_value()) {
        j["openWorldHint"] = *value.openWorldHint;
    }
}

inline void from_json(const nlohmann::json& j, tool_annotations& value) {
    if (j.contains("title")) {
        value.title = j.at("title").get<std::string>();
    } else {
        value.title.reset();
    }
    if (j.contains("readOnlyHint")) {
        value.readOnlyHint = j.at("readOnlyHint").get<bool>();
    } else {
        value.readOnlyHint.reset();
    }
    if (j.contains("destructiveHint")) {
        value.destructiveHint = j.at("destructiveHint").get<bool>();
    } else {
        value.destructiveHint.reset();
    }
    if (j.contains("idempotentHint")) {
        value.idempotentHint = j.at("idempotentHint").get<bool>();
    } else {
        value.idempotentHint.reset();
    }
    if (j.contains("openWorldHint")) {
        value.openWorldHint = j.at("openWorldHint").get<bool>();
    } else {
        value.openWorldHint.reset();
    }
}

struct server_info {
    std::string name = "synapse-mcp-server";
    std::string version = "0.6.0";
    std::optional<std::string> title = std::nullopt;
    std::optional<std::string> description = std::nullopt;
    std::optional<std::string> websiteUrl = std::nullopt;
    std::vector<icon> icons = {}; // NOLINT(readability-redundant-member-init)
};

inline void to_json(nlohmann::json& j, const server_info& info) {
    j = nlohmann::json{{"name", info.name}, {"version", info.version}};
    if (info.title.has_value()) {
        j["title"] = *info.title;
    }
    if (info.description.has_value()) {
        j["description"] = *info.description;
    }
    if (info.websiteUrl.has_value()) {
        j["websiteUrl"] = *info.websiteUrl;
    }
    if (!info.icons.empty()) {
        j["icons"] = info.icons;
    }
}

inline void from_json(const nlohmann::json& j, server_info& info) {
    j.at("name").get_to(info.name);
    j.at("version").get_to(info.version);
    if (j.contains("title")) {
        info.title = j.at("title").get<std::string>();
    } else {
        info.title.reset();
    }
    if (j.contains("description")) {
        info.description = j.at("description").get<std::string>();
    } else {
        info.description.reset();
    }
    if (j.contains("websiteUrl")) {
        info.websiteUrl = j.at("websiteUrl").get<std::string>();
    } else {
        info.websiteUrl.reset();
    }
    if (j.contains("icons")) {
        j.at("icons").get_to(info.icons);
    } else {
        info.icons.clear();
    }
}

struct tool {
    std::string name;
    std::string description;
    schema inputSchema;
    std::optional<std::string> title = std::nullopt;
    std::optional<schema> outputSchema = std::nullopt;
    std::optional<tool_annotations> annotations = std::nullopt;
    std::vector<icon> icons = {}; // NOLINT(readability-redundant-member-init)
};

inline void to_json(nlohmann::json& j, const tool& t) {
    j = nlohmann::json{{"name", t.name}, {"description", t.description}, {"inputSchema", t.inputSchema}};
    if (t.title.has_value()) {
        j["title"] = *t.title;
    }
    if (t.outputSchema.has_value()) {
        j["outputSchema"] = *t.outputSchema;
    }
    if (t.annotations.has_value()) {
        j["annotations"] = *t.annotations;
    }
    if (!t.icons.empty()) {
        j["icons"] = t.icons;
    }
}

inline void from_json(const nlohmann::json& j, tool& t) {
    j.at("name").get_to(t.name);
    t.description = j.value("description", std::string{});
    j.at("inputSchema").get_to(t.inputSchema);
    if (j.contains("title")) {
        t.title = j.at("title").get<std::string>();
    } else {
        t.title.reset();
    }
    if (j.contains("outputSchema")) {
        t.outputSchema = j.at("outputSchema");
    } else {
        t.outputSchema.reset();
    }
    if (j.contains("annotations")) {
        t.annotations = j.at("annotations").get<tool_annotations>();
    } else {
        t.annotations.reset();
    }
    if (j.contains("icons")) {
        j.at("icons").get_to(t.icons);
    } else {
        t.icons.clear();
    }
}

struct resource {
    std::string uri;
    std::string name;
    std::string description;
    std::optional<std::string> mimeType = std::nullopt;
    std::optional<std::string> title = std::nullopt;
    std::optional<std::uint64_t> size = std::nullopt;
    std::optional<content_annotations> annotations = std::nullopt;
    std::vector<icon> icons = {}; // NOLINT(readability-redundant-member-init)
};

inline void to_json(nlohmann::json& j, const resource& r) {
    j = nlohmann::json{{"uri", r.uri}, {"name", r.name}, {"description", r.description}};
    if (r.mimeType.has_value()) {
        j["mimeType"] = *r.mimeType;
    }
    if (r.title.has_value()) {
        j["title"] = *r.title;
    }
    if (r.size.has_value()) {
        j["size"] = *r.size;
    }
    if (r.annotations.has_value()) {
        j["annotations"] = *r.annotations;
    }
    if (!r.icons.empty()) {
        j["icons"] = r.icons;
    }
}

inline void from_json(const nlohmann::json& j, resource& r) {
    j.at("uri").get_to(r.uri);
    j.at("name").get_to(r.name);
    r.description = j.value("description", std::string{});
    if (j.contains("mimeType")) {
        r.mimeType = j.at("mimeType").get<std::string>();
    } else {
        r.mimeType.reset();
    }
    if (j.contains("title")) {
        r.title = j.at("title").get<std::string>();
    } else {
        r.title.reset();
    }
    if (j.contains("size")) {
        r.size = j.at("size").get<std::uint64_t>();
    } else {
        r.size.reset();
    }
    if (j.contains("annotations")) {
        r.annotations = j.at("annotations").get<content_annotations>();
    } else {
        r.annotations.reset();
    }
    if (j.contains("icons")) {
        j.at("icons").get_to(r.icons);
    } else {
        r.icons.clear();
    }
}

struct resource_template {
    std::string uriTemplate;
    std::string name;
    std::string description;
    std::optional<std::string> mimeType = std::nullopt;
    std::optional<std::string> title = std::nullopt;
    std::optional<content_annotations> annotations = std::nullopt;
    std::vector<icon> icons = {}; // NOLINT(readability-redundant-member-init)
};

inline void to_json(nlohmann::json& j, const resource_template& rt) {
    j = nlohmann::json{{"uriTemplate", rt.uriTemplate}, {"name", rt.name}, {"description", rt.description}};
    if (rt.mimeType.has_value()) {
        j["mimeType"] = *rt.mimeType;
    }
    if (rt.title.has_value()) {
        j["title"] = *rt.title;
    }
    if (rt.annotations.has_value()) {
        j["annotations"] = *rt.annotations;
    }
    if (!rt.icons.empty()) {
        j["icons"] = rt.icons;
    }
}

inline void from_json(const nlohmann::json& j, resource_template& rt) {
    j.at("uriTemplate").get_to(rt.uriTemplate);
    j.at("name").get_to(rt.name);
    rt.description = j.value("description", std::string{});
    if (j.contains("mimeType")) {
        rt.mimeType = j.at("mimeType").get<std::string>();
    } else {
        rt.mimeType.reset();
    }
    if (j.contains("title")) {
        rt.title = j.at("title").get<std::string>();
    } else {
        rt.title.reset();
    }
    if (j.contains("annotations")) {
        rt.annotations = j.at("annotations").get<content_annotations>();
    } else {
        rt.annotations.reset();
    }
    if (j.contains("icons")) {
        j.at("icons").get_to(rt.icons);
    } else {
        rt.icons.clear();
    }
}

struct prompt_argument {
    std::string name;
    std::string description;
    bool required = false;
    std::optional<std::string> title = std::nullopt;
};

inline void to_json(nlohmann::json& j, const prompt_argument& pa) {
    j = nlohmann::json{{"name", pa.name}, {"description", pa.description}, {"required", pa.required}};
    if (pa.title.has_value()) {
        j["title"] = *pa.title;
    }
}

inline void from_json(const nlohmann::json& j, prompt_argument& pa) {
    j.at("name").get_to(pa.name);
    pa.description = j.value("description", std::string{});
    pa.required = j.value("required", false);
    if (j.contains("title")) {
        pa.title = j.at("title").get<std::string>();
    } else {
        pa.title.reset();
    }
}

struct prompt {
    std::string name;
    std::string description;
    std::vector<prompt_argument> arguments = {}; // NOLINT(readability-redundant-member-init)
    std::optional<std::string> title = std::nullopt;
    std::vector<icon> icons = {}; // NOLINT(readability-redundant-member-init)
};

inline void to_json(nlohmann::json& j, const prompt& p) {
    j = nlohmann::json{{"name", p.name}, {"description", p.description}};
    if (!p.arguments.empty()) {
        j["arguments"] = p.arguments;
    }
    if (p.title.has_value()) {
        j["title"] = *p.title;
    }
    if (!p.icons.empty()) {
        j["icons"] = p.icons;
    }
}

inline void from_json(const nlohmann::json& j, prompt& p) {
    j.at("name").get_to(p.name);
    p.description = j.value("description", std::string{});
    if (j.contains("arguments")) {
        j.at("arguments").get_to(p.arguments);
    } else {
        p.arguments.clear();
    }
    if (j.contains("title")) {
        p.title = j.at("title").get<std::string>();
    } else {
        p.title.reset();
    }
    if (j.contains("icons")) {
        j.at("icons").get_to(p.icons);
    } else {
        p.icons.clear();
    }
}

} // namespace synapse

#pragma once

#include <synapse/detail/content_codec.hpp>
#include <synapse/detail/mime.hpp>
#include <synapse/detail/pagination.hpp>
#include <synapse/detail/schema_validator.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/uri.hpp>
#include <synapse/detail/uri_template.hpp>
#include <synapse/handlers.hpp>
#include <synapse/protocol.hpp>
#include <synapse/server_options.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace synapse {

class server;

namespace detail {

struct registered_tool {
    tool descriptor;
    tool_handler handler;
    compiled_schema validator;
    std::optional<compiled_schema> output_validator;
    tool_policy policy{};
    std::shared_ptr<tool_runtime_state> runtime_state;
};

struct registered_resource {
    resource descriptor;
    resource_handler handler;
};

struct registered_resource_template {
    resource_template descriptor;
    resource_template_handler handler;
    compiled_uri_template compiled;
};

struct registered_prompt {
    prompt descriptor;
    prompt_handler handler;
};

struct registry_snapshot {
    std::map<std::string, std::shared_ptr<const registered_tool>, std::less<>> tools;
    std::map<std::string, std::shared_ptr<const registered_resource>, std::less<>> resources;
    std::vector<std::shared_ptr<const registered_resource_template>> resource_templates;
    std::map<std::string, std::size_t, std::less<>> resource_template_index;
    std::map<std::string, std::shared_ptr<const registered_prompt>, std::less<>> prompts;
    std::map<std::string, std::shared_ptr<const completion_handler>, std::less<>> prompt_completions;
    std::map<std::string, std::shared_ptr<const completion_handler>, std::less<>> template_completions;
    std::shared_ptr<const completion_handler> fallback_completion;

    std::uint64_t tools_generation = 0;
    std::uint64_t resources_generation = 0;
    std::uint64_t resource_templates_generation = 0;
    std::uint64_t prompts_generation = 0;

    [[nodiscard]] bool has_completions() const noexcept {
        return static_cast<bool>(fallback_completion) ||
               !prompt_completions.empty() || !template_completions.empty();
    }

    [[nodiscard]] bool matches_resource_uri(std::string_view uri) const {
        if (resources.contains(uri)) return true;
        for (const auto& entry : resource_templates) {
            if (entry->compiled.match(uri).has_value()) return true;
        }
        return false;
    }
};

struct registry_delta {
    bool tools_changed = false;
    bool resources_changed = false;
    bool resource_templates_changed = false;
    bool prompts_changed = false;
    bool resources_removed = false;

    [[nodiscard]] bool any_resource_surface_changed() const noexcept {
        return resources_changed || resource_templates_changed;
    }
};

namespace registry_internal {

[[nodiscard]] inline std::expected<void, sdk_error> state_err(const char* message) {
    return std::unexpected(sdk_error{sdk_errc::invalid_state, message});
}
[[nodiscard]] inline std::expected<void, sdk_error> schema_err(const char* message) {
    return std::unexpected(sdk_error{sdk_errc::invalid_schema, message});
}
[[nodiscard]] inline response rpc_failure(json_rpc_id id, int code, const char* message) {
    response reply; reply.id = std::move(id); reply.err = error{code, message}; return reply;
}
[[nodiscard]] inline response rpc_failure(json_rpc_id id, error_code code, const char* message) {
    return rpc_failure(std::move(id), static_cast<int>(code), message);
}
[[nodiscard]] inline response rpc_tool_failure(json_rpc_id id) {
    response reply; reply.id = std::move(id);
    reply.result = nlohmann::json{
        {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Tool output rejected"}}})},
        {"isError", true}
    };
    return reply;
}

template<class Map, class Emit>
[[nodiscard]] inline response dispatch_list_page(
    const request& req, list_method method, const char* field,
    const Map& items, std::uint64_t generation,
    const server_options& options, Emit&& emit_item) {
    std::optional<std::string_view> cursor;
    if (req.params) {
        if (!req.params->is_object())
            return rpc_failure(req.id, error_code::invalid_params, "Invalid list parameters");
        if (req.params->contains("cursor")) {
            if (!(*req.params)["cursor"].is_string())
                return rpc_failure(req.id, error_code::invalid_params, "Invalid pagination cursor");
            cursor = (*req.params)["cursor"].get_ref<const std::string&>();
        }
    }
    auto slice = paginate_static(items.size(), options.list_page_size, cursor, method, generation);
    if (!slice) return rpc_failure(req.id, error_code::invalid_params, "Invalid pagination cursor");
    auto out = nlohmann::json::array();
    auto it = items.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(slice->begin));
    for (std::size_t i = slice->begin; i < slice->end; ++i, ++it) out.push_back(emit_item(*it));
    response reply; reply.id = req.id;
    reply.result = nlohmann::json{{field, std::move(out)}};
    if (slice->next_cursor) (*reply.result)["nextCursor"] = std::move(*slice->next_cursor);
    return reply;
}

[[nodiscard]] inline response encode_resource_reply(
    const request& req, const std::string& uri,
    const std::optional<std::string>& fallback_mime,
    const std::expected<resource_result, handler_error>& result,
    const server_policy& policy, const server_options& options,
    const request_context& context) {
    if (!result || result->contents.empty())
        return rpc_failure(req.id, error_code::internal_error, "Internal error");
    auto contents = nlohmann::json::array();
    for (const auto& rc : result->contents) {
        auto encoded = encode_resource_contents(
            rc, uri, fallback_mime, req.method, policy, options, context);
        if (!encoded) return rpc_failure(req.id, error_code::internal_error, "Internal error");
        contents.push_back(std::move(*encoded));
    }
    response reply; reply.id = req.id;
    reply.result = nlohmann::json{{"contents", std::move(contents)}};
    return reply;
}

} // namespace registry_internal

[[nodiscard]] inline std::expected<void, sdk_error> validate_tool_policy(const tool_policy& policy) {
    if (policy.max_concurrency.has_value() && *policy.max_concurrency == 0) {
        return registry_internal::state_err("Invalid tool max_concurrency");
    }
    if (policy.concurrency == tool_concurrency::exclusive &&
        policy.max_concurrency.has_value() && *policy.max_concurrency > 1) {
        return registry_internal::state_err("Exclusive tool max_concurrency cannot exceed 1");
    }
    if (policy.deadline.has_value() && *policy.deadline <= std::chrono::milliseconds::zero()) {
        return registry_internal::state_err("Invalid tool deadline");
    }
    if (policy.rate_limit.has_value()) {
        if (policy.rate_limit->burst == 0 ||
            !std::isfinite(policy.rate_limit->requests_per_second) ||
            policy.rate_limit->requests_per_second <= 0.0) {
            return registry_internal::state_err("Invalid tool rate limit");
        }
    }
    return {};
}

inline std::expected<void, sdk_error> apply_tool_upsert(
    registry_snapshot& staged, registry_delta& delta,
    tool descriptor, tool_handler handler, const schema_catalog& catalog,
    bool replace, std::size_t max_icon_data_bytes, tool_policy policy = {}) {
    if (auto valid_policy = validate_tool_policy(policy); !valid_policy) {
        return valid_policy;
    }
    std::shared_ptr<tool_runtime_state> state;
    if (replace) {
        const auto existing = staged.tools.find(descriptor.name);
        if (existing == staged.tools.end())
            return registry_internal::state_err("Tool is not registered");
        // Preserve runtime_state across replace_tool so active counter spans in-flight calls.
        state = existing->second->runtime_state;
    } else if (staged.tools.contains(descriptor.name)) {
        return registry_internal::schema_err("Invalid tool descriptor");
    }
    if (!state) state = std::make_shared<tool_runtime_state>();
    if (!handler || descriptor.name.empty() || !server_policy::valid_text(descriptor.name) ||
        !server_policy::valid_text(descriptor.description) ||
        !valid_optional_text(descriptor.title) ||
        !valid_tool_annotations(descriptor.annotations) ||
        !valid_icons(descriptor.icons, max_icon_data_bytes) ||
        !valid_schema_object_root(descriptor.inputSchema)) {
        return registry_internal::schema_err("Invalid tool descriptor");
    }
    auto validator = compile_schema(descriptor.inputSchema, catalog);
    if (!validator) return std::unexpected(validator.error());
    std::optional<compiled_schema> output_validator;
    if (descriptor.outputSchema.has_value()) {
        if (!valid_schema_object_root(*descriptor.outputSchema))
            return registry_internal::schema_err("Invalid tool output schema");
        auto compiled_output = compile_schema(*descriptor.outputSchema, catalog);
        if (!compiled_output) return std::unexpected(compiled_output.error());
        output_validator.emplace(std::move(*compiled_output));
    }
    auto key = descriptor.name;
    auto entry = std::make_shared<const registered_tool>(registered_tool{
        std::move(descriptor), std::move(handler),
        std::move(*validator), std::move(output_validator),
        policy, std::move(state)
    });
    staged.tools.insert_or_assign(std::move(key), std::move(entry));
    delta.tools_changed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_tool_unregister(
    registry_snapshot& staged, registry_delta& delta, std::string_view name) {
    const auto it = staged.tools.find(name);
    if (it == staged.tools.end()) return registry_internal::state_err("Tool is not registered");
    staged.tools.erase(it);
    delta.tools_changed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_resource_upsert(
    registry_snapshot& staged, registry_delta& delta,
    resource descriptor, resource_handler handler,
    bool replace, std::size_t max_icon_data_bytes) {
    if (replace) {
        if (!staged.resources.contains(descriptor.uri))
            return registry_internal::state_err("Resource is not registered");
    } else if (staged.resources.contains(descriptor.uri)) {
        return registry_internal::state_err("Invalid resource descriptor");
    }
    if (!handler || !valid_resource_uri(descriptor.uri) || descriptor.name.empty() ||
        !server_policy::valid_text(descriptor.name) ||
        !server_policy::valid_text(descriptor.description) ||
        (descriptor.mimeType && !valid_mime_type(*descriptor.mimeType)) ||
        !valid_optional_text(descriptor.title) ||
        !valid_optional_content_annotations(descriptor.annotations) ||
        !valid_icons(descriptor.icons, max_icon_data_bytes)) {
        return registry_internal::state_err("Invalid resource descriptor");
    }
    auto key = descriptor.uri;
    auto entry = std::make_shared<const registered_resource>(registered_resource{
        std::move(descriptor), std::move(handler)
    });
    staged.resources.insert_or_assign(std::move(key), std::move(entry));
    delta.resources_changed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_resource_unregister(
    registry_snapshot& staged, registry_delta& delta, std::string_view uri) {
    const auto it = staged.resources.find(uri);
    if (it == staged.resources.end()) return registry_internal::state_err("Resource is not registered");
    staged.resources.erase(it);
    delta.resources_changed = true;
    delta.resources_removed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_resource_template_upsert(
    registry_snapshot& staged, registry_delta& delta,
    resource_template descriptor, resource_template_handler handler,
    bool replace, std::size_t max_icon_data_bytes) {
    const auto existing = staged.resource_template_index.find(descriptor.uriTemplate);
    if (replace) {
        if (existing == staged.resource_template_index.end())
            return registry_internal::state_err("Resource template is not registered");
    } else if (existing != staged.resource_template_index.end()) {
        return registry_internal::schema_err("Invalid resource template descriptor");
    }
    if (!handler || descriptor.name.empty() ||
        !server_policy::valid_text(descriptor.name) ||
        !server_policy::valid_text(descriptor.description) ||
        (descriptor.mimeType && !valid_mime_type(*descriptor.mimeType)) ||
        !valid_optional_text(descriptor.title) ||
        !valid_optional_content_annotations(descriptor.annotations) ||
        !valid_icons(descriptor.icons, max_icon_data_bytes)) {
        return registry_internal::schema_err("Invalid resource template descriptor");
    }
    auto compiled = compile_uri_template(descriptor.uriTemplate);
    if (!compiled) return std::unexpected(compiled.error());
    auto key = descriptor.uriTemplate;
    auto entry = std::make_shared<const registered_resource_template>(registered_resource_template{
        std::move(descriptor), std::move(handler), std::move(*compiled)
    });
    if (replace) {
        staged.resource_templates[existing->second] = std::move(entry);
    } else {
        const std::size_t index = staged.resource_templates.size();
        staged.resource_templates.reserve(index + 1);
        staged.resource_template_index.emplace(std::move(key), index);
        staged.resource_templates.push_back(std::move(entry));
    }
    delta.resource_templates_changed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_resource_template_unregister(
    registry_snapshot& staged, registry_delta& delta, std::string_view uri_template) {
    const auto it = staged.resource_template_index.find(uri_template);
    if (it == staged.resource_template_index.end())
        return registry_internal::state_err("Resource template is not registered");
    const std::size_t removed_index = it->second;
    staged.resource_templates.erase(
        staged.resource_templates.begin() + static_cast<std::ptrdiff_t>(removed_index));
    staged.resource_template_index.erase(it);
    for (auto& [k, idx] : staged.resource_template_index) {
        if (idx > removed_index) --idx;
    }
    if (const auto comp = staged.template_completions.find(uri_template);
        comp != staged.template_completions.end()) {
        staged.template_completions.erase(comp);
    }
    delta.resource_templates_changed = true;
    delta.resources_removed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_prompt_upsert(
    registry_snapshot& staged, registry_delta& delta,
    prompt descriptor, prompt_handler handler,
    bool replace, std::size_t max_icon_data_bytes) {
    if (replace) {
        if (!staged.prompts.contains(descriptor.name))
            return registry_internal::state_err("Prompt is not registered");
    } else if (staged.prompts.contains(descriptor.name)) {
        return registry_internal::state_err("Invalid prompt descriptor");
    }
    if (!handler || descriptor.name.empty() || !server_policy::valid_text(descriptor.name) ||
        !server_policy::valid_text(descriptor.description) ||
        !valid_optional_text(descriptor.title) ||
        !valid_icons(descriptor.icons, max_icon_data_bytes)) {
        return registry_internal::state_err("Invalid prompt descriptor");
    }
    std::map<std::string, bool> names;
    for (const auto& argument : descriptor.arguments) {
        if (argument.name.empty() || !server_policy::valid_text(argument.name) ||
            !server_policy::valid_text(argument.description) ||
            !valid_optional_text(argument.title) ||
            !names.emplace(argument.name, argument.required).second) {
            return registry_internal::state_err("Invalid prompt descriptor");
        }
    }
    auto key = descriptor.name;
    auto entry = std::make_shared<const registered_prompt>(registered_prompt{
        std::move(descriptor), std::move(handler)
    });
    staged.prompts.insert_or_assign(std::move(key), std::move(entry));
    delta.prompts_changed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_prompt_unregister(
    registry_snapshot& staged, registry_delta& delta, std::string_view name) {
    const auto it = staged.prompts.find(name);
    if (it == staged.prompts.end()) return registry_internal::state_err("Prompt is not registered");
    staged.prompts.erase(it);
    if (const auto comp = staged.prompt_completions.find(name);
        comp != staged.prompt_completions.end()) {
        staged.prompt_completions.erase(comp);
    }
    delta.prompts_changed = true;
    return {};
}

inline std::expected<void, sdk_error> apply_prompt_completion_upsert(
    registry_snapshot& staged, std::string prompt_name, completion_handler handler, bool replace) {
    if (!handler || !staged.prompts.contains(prompt_name) ||
        (replace != staged.prompt_completions.contains(prompt_name))) {
        return registry_internal::state_err("Invalid prompt completion registration");
    }
    staged.prompt_completions.insert_or_assign(
        std::move(prompt_name), std::make_shared<const completion_handler>(std::move(handler)));
    return {};
}

inline std::expected<void, sdk_error> apply_prompt_completion_unregister(
    registry_snapshot& staged, std::string_view prompt_name) {
    const auto it = staged.prompt_completions.find(prompt_name);
    if (it == staged.prompt_completions.end())
        return registry_internal::state_err("Prompt completion is not registered");
    staged.prompt_completions.erase(it);
    return {};
}

inline std::expected<void, sdk_error> apply_template_completion_upsert(
    registry_snapshot& staged, std::string uri_template, completion_handler handler, bool replace) {
    if (!handler || !staged.resource_template_index.contains(uri_template) ||
        (replace != staged.template_completions.contains(uri_template))) {
        return registry_internal::state_err("Invalid resource template completion registration");
    }
    staged.template_completions.insert_or_assign(
        std::move(uri_template), std::make_shared<const completion_handler>(std::move(handler)));
    return {};
}

inline std::expected<void, sdk_error> apply_template_completion_unregister(
    registry_snapshot& staged, std::string_view uri_template) {
    const auto it = staged.template_completions.find(uri_template);
    if (it == staged.template_completions.end())
        return registry_internal::state_err("Resource template completion is not registered");
    staged.template_completions.erase(it);
    return {};
}

inline std::expected<void, sdk_error> apply_fallback_completion_upsert(
    registry_snapshot& staged, completion_handler handler, bool replace) {
    if (!handler || (replace != static_cast<bool>(staged.fallback_completion)))
        return registry_internal::state_err("Invalid completion registration");
    staged.fallback_completion = std::make_shared<const completion_handler>(std::move(handler));
    return {};
}

inline std::expected<void, sdk_error> apply_fallback_completion_unregister(registry_snapshot& staged) {
    if (!staged.fallback_completion)
        return registry_internal::state_err("Fallback completion is not registered");
    staged.fallback_completion.reset();
    return {};
}

struct op_upsert_tool { tool descriptor; tool_handler handler; schema_catalog catalog; bool replace; tool_policy policy{}; };
struct op_unregister_tool { std::string name; };
struct op_upsert_resource { resource descriptor; resource_handler handler; bool replace; };
struct op_unregister_resource { std::string uri; };
struct op_upsert_resource_template { resource_template descriptor; resource_template_handler handler; bool replace; };
struct op_unregister_resource_template { std::string uri_template; };
struct op_upsert_prompt { prompt descriptor; prompt_handler handler; bool replace; };
struct op_unregister_prompt { std::string name; };
struct op_upsert_prompt_completion { std::string prompt_name; completion_handler handler; bool replace; };
struct op_unregister_prompt_completion { std::string prompt_name; };
struct op_upsert_template_completion { std::string uri_template; completion_handler handler; bool replace; };
struct op_unregister_template_completion { std::string uri_template; };
struct op_upsert_fallback_completion { completion_handler handler; bool replace; };
struct op_unregister_fallback_completion {};

using registry_op = std::variant<
    op_upsert_tool, op_unregister_tool,
    op_upsert_resource, op_unregister_resource,
    op_upsert_resource_template, op_unregister_resource_template,
    op_upsert_prompt, op_unregister_prompt,
    op_upsert_prompt_completion, op_unregister_prompt_completion,
    op_upsert_template_completion, op_unregister_template_completion,
    op_upsert_fallback_completion, op_unregister_fallback_completion>;

inline std::expected<void, sdk_error> apply_registry_ops(
    registry_snapshot& staged, registry_delta& delta,
    std::vector<registry_op> ops, std::size_t max_icon_data_bytes) {
    for (auto& op : ops) {
        auto result = std::visit([&](auto& item) -> std::expected<void, sdk_error> {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, op_upsert_tool>)
                return apply_tool_upsert(staged, delta, std::move(item.descriptor),
                    std::move(item.handler), item.catalog, item.replace, max_icon_data_bytes, item.policy);
            else if constexpr (std::is_same_v<T, op_unregister_tool>)
                return apply_tool_unregister(staged, delta, item.name);
            else if constexpr (std::is_same_v<T, op_upsert_resource>)
                return apply_resource_upsert(staged, delta, std::move(item.descriptor),
                    std::move(item.handler), item.replace, max_icon_data_bytes);
            else if constexpr (std::is_same_v<T, op_unregister_resource>)
                return apply_resource_unregister(staged, delta, item.uri);
            else if constexpr (std::is_same_v<T, op_upsert_resource_template>)
                return apply_resource_template_upsert(staged, delta, std::move(item.descriptor),
                    std::move(item.handler), item.replace, max_icon_data_bytes);
            else if constexpr (std::is_same_v<T, op_unregister_resource_template>)
                return apply_resource_template_unregister(staged, delta, item.uri_template);
            else if constexpr (std::is_same_v<T, op_upsert_prompt>)
                return apply_prompt_upsert(staged, delta, std::move(item.descriptor),
                    std::move(item.handler), item.replace, max_icon_data_bytes);
            else if constexpr (std::is_same_v<T, op_unregister_prompt>)
                return apply_prompt_unregister(staged, delta, item.name);
            else if constexpr (std::is_same_v<T, op_upsert_prompt_completion>)
                return apply_prompt_completion_upsert(staged, std::move(item.prompt_name),
                    std::move(item.handler), item.replace);
            else if constexpr (std::is_same_v<T, op_unregister_prompt_completion>)
                return apply_prompt_completion_unregister(staged, item.prompt_name);
            else if constexpr (std::is_same_v<T, op_upsert_template_completion>)
                return apply_template_completion_upsert(staged, std::move(item.uri_template),
                    std::move(item.handler), item.replace);
            else if constexpr (std::is_same_v<T, op_unregister_template_completion>)
                return apply_template_completion_unregister(staged, item.uri_template);
            else if constexpr (std::is_same_v<T, op_upsert_fallback_completion>)
                return apply_fallback_completion_upsert(staged, std::move(item.handler), item.replace);
            else {
                static_assert(std::is_same_v<T, op_unregister_fallback_completion>);
                return apply_fallback_completion_unregister(staged);
            }
        }, op);
        if (!result) return result;
    }
    return {};
}

[[nodiscard]] inline nlohmann::json build_server_capabilities(
    const registry_snapshot& snap, const server_options& options) {
    nlohmann::json capabilities = nlohmann::json::object();
    if (!snap.prompts.empty() || options.enable_prompts_list_changed) {
        nlohmann::json cap = nlohmann::json::object();
        if (options.enable_prompts_list_changed) cap["listChanged"] = true;
        capabilities["prompts"] = std::move(cap);
    }
    if (!snap.resources.empty() || !snap.resource_templates.empty() ||
        options.enable_resources_list_changed || options.enable_resource_subscriptions) {
        nlohmann::json cap = nlohmann::json::object();
        if (options.enable_resource_subscriptions) cap["subscribe"] = true;
        if (options.enable_resources_list_changed) cap["listChanged"] = true;
        capabilities["resources"] = std::move(cap);
    }
    if (!snap.tools.empty() || options.enable_tools_list_changed) {
        nlohmann::json cap = nlohmann::json::object();
        if (options.enable_tools_list_changed) cap["listChanged"] = true;
        capabilities["tools"] = std::move(cap);
    }
    if (options.enable_logging) capabilities["logging"] = nlohmann::json::object();
    if (snap.has_completions()) capabilities["completions"] = nlohmann::json::object();
    return capabilities;
}

struct tool_call_outcome {
    int rejected_code = 0;
    std::string_view rejected_reason;
};

[[nodiscard]] inline response dispatch_tools_call(
    const request& req, const request_context& context,
    const registry_snapshot& snap, server_policy& policy, const server_options& options,
    tool_call_outcome* outcome = nullptr) {
    if (!req.params || !req.params->is_object() || !req.params->contains("name") ||
        !(*req.params)["name"].is_string() ||
        (req.params->contains("arguments") && !(*req.params)["arguments"].is_object()))
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid tool parameters");
    const auto found = snap.tools.find((*req.params)["name"].get_ref<const std::string&>());
    if (found == snap.tools.end())
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Unknown tool");
    if (!policy.allow(found->first, context)) {
        if (outcome) { outcome->rejected_code = -32050; outcome->rejected_reason = "access_denied"; }
        auto denied = registry_internal::rpc_failure(req.id, -32050, "Access denied");
        denied.err->data = nlohmann::json{{"reason", "access_denied"}};
        return denied;
    }
    auto admitted = policy.try_admit_tool(found->second->policy, found->second->runtime_state);
    if (!admitted) {
        if (admitted.error() == admission_status::concurrency_limit) {
            if (outcome) { outcome->rejected_code = -32054; outcome->rejected_reason = "concurrency_limit"; }
            auto capped = registry_internal::rpc_failure(req.id, -32054, "Concurrency limit reached");
            capped.err->data = nlohmann::json{{"reason", "concurrency_limit"}};
            return capped;
        }
        const std::string_view scope = (admitted.error() == admission_status::tool_rate_limited) ? "tool" : "global";
        if (outcome) { outcome->rejected_code = -32051; outcome->rejected_reason = "rate_limited"; }
        auto limited = registry_internal::rpc_failure(req.id, -32051, "Rate limited");
        limited.err->data = nlohmann::json{{"reason", "rate_limited"}, {"scope", scope}};
        return limited;
    }
    auto arguments = req.params->value("arguments", nlohmann::json::object());
    auto valid = found->second->validator.validate(arguments);
    if (!valid) {
        if (valid.error().kind != validation_failure_kind::instance_mismatch)
            return registry_internal::rpc_failure(req.id, error_code::internal_error, "Internal error");
        std::string message = "Tool arguments do not match schema";
        const auto& instance_pointer = valid.error().instance_pointer;
        const auto& schema_pointer = valid.error().schema_pointer;
        if (!instance_pointer.empty() && !schema_pointer.empty())
            message += " (instance: " + instance_pointer + ", schema: " + schema_pointer + ")";
        else if (!instance_pointer.empty())
            message += " (instance: " + instance_pointer + ")";
        else if (!schema_pointer.empty())
            message += " (schema: " + schema_pointer + ")";
        auto text = policy.filter(req.method, message, context);
        if (!text) return registry_internal::rpc_tool_failure(req.id);
        response reply; reply.id = req.id;
        reply.result = nlohmann::json{
            {"content", nlohmann::json::array({{{"type", "text"}, {"text", std::move(*text)}}})},
            {"isError", true}
        };
        return reply;
    }
    auto result = found->second->handler(arguments, context);
    response reply; reply.id = req.id;
    if (!result) {
        auto filtered = policy.filter(req.method, result.error().public_message, context);
        if (!filtered) return registry_internal::rpc_tool_failure(req.id);
        reply.result = nlohmann::json{
            {"content", nlohmann::json::array({{{"type", "text"}, {"text", std::move(*filtered)}}})},
            {"isError", true}
        };
        return reply;
    }
    auto encoded = encode_tool_success(*result, found->second->output_validator, policy, options, context);
    if (!encoded) return registry_internal::rpc_tool_failure(req.id);
    reply.result = std::move(*encoded);
    return reply;
}

[[nodiscard]] inline response dispatch_prompts_get(
    const request& req, const request_context& context,
    const registry_snapshot& snap, const server_policy& policy, const server_options& options) {
    if (!req.params || !req.params->is_object() || !req.params->contains("name") ||
        !(*req.params)["name"].is_string() ||
        (req.params->contains("arguments") && !(*req.params)["arguments"].is_object()))
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid prompt parameters");
    const auto found = snap.prompts.find((*req.params)["name"].get_ref<const std::string&>());
    if (found == snap.prompts.end())
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Unknown prompt");
    const auto arguments = req.params->value("arguments", nlohmann::json::object());
    std::map<std::string, std::string> values;
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        const auto& descriptors = found->second->descriptor.arguments;
        if (!it.value().is_string() || std::none_of(descriptors.begin(), descriptors.end(),
            [&](const auto& argument) { return argument.name == it.key(); }))
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid prompt arguments");
        values.emplace(it.key(), it.value().get<std::string>());
    }
    for (const auto& argument : found->second->descriptor.arguments)
        if (argument.required && !values.contains(argument.name))
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid prompt arguments");
    auto result = found->second->handler(values, context);
    if (!result) return registry_internal::rpc_failure(req.id, error_code::internal_error, "Internal error");
    auto messages = nlohmann::json::array();
    for (const auto& message : result->messages) {
        if (message.role != prompt_role::user && message.role != prompt_role::assistant)
            return registry_internal::rpc_failure(req.id, error_code::internal_error, "Internal error");
        auto content = encode_content_block(message.content, req.method, policy, options, context);
        if (!content) return registry_internal::rpc_failure(req.id, error_code::internal_error, "Internal error");
        messages.push_back({{"role", message.role == prompt_role::user ? "user" : "assistant"},
                            {"content", std::move(*content)}});
    }
    response reply; reply.id = req.id;
    reply.result = nlohmann::json{{"messages", std::move(messages)}};
    if (result->description) {
        auto description = policy.filter(req.method, *result->description, context);
        if (!description) return registry_internal::rpc_failure(req.id, error_code::internal_error, "Internal error");
        (*reply.result)["description"] = std::move(*description);
    }
    return reply;
}

[[nodiscard]] inline response dispatch_resources_read(
    const request& req, const request_context& context,
    const registry_snapshot& snap, const server_policy& policy, const server_options& options) {
    if (!req.params || !req.params->is_object() || !req.params->contains("uri") ||
        !(*req.params)["uri"].is_string())
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid resource parameters");
    const auto& uri = (*req.params)["uri"].get_ref<const std::string&>();
    if (!valid_resource_uri(uri))
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid resource parameters");
    if (const auto found = snap.resources.find(uri); found != snap.resources.end())
        return registry_internal::encode_resource_reply(
            req, uri, found->second->descriptor.mimeType,
            found->second->handler(context), policy, options, context);
    for (const auto& entry : snap.resource_templates)
        if (auto vars = entry->compiled.match(uri))
            return registry_internal::encode_resource_reply(
                req, uri, entry->descriptor.mimeType,
                entry->handler(uri, *vars, context), policy, options, context);
    return registry_internal::rpc_failure(req.id, -32002, "Resource not found");
}

[[nodiscard]] inline response dispatch_completion(
    const request& req, const request_context& context,
    const registry_snapshot& snap, const server_policy& policy) {
    if (!snap.has_completions())
        return registry_internal::rpc_failure(req.id, error_code::method_not_found, "Method not found");
    if (!req.params || !req.params->is_object() ||
        !req.params->contains("ref") || !(*req.params)["ref"].is_object() ||
        !req.params->contains("argument") || !(*req.params)["argument"].is_object())
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion parameters");
    const auto& ref = (*req.params)["ref"];
    const auto& arg = (*req.params)["argument"];
    if (!ref.contains("type") || !ref["type"].is_string() ||
        !arg.contains("name") || !arg["name"].is_string() ||
        !arg.contains("value") || !arg["value"].is_string())
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion parameters");
    completion_request creq{};
    creq.argument_name = arg["name"].get<std::string>();
    creq.argument_value = arg["value"].get<std::string>();
    if (req.params->contains("context")) {
        const auto& ctx = (*req.params)["context"];
        if (!ctx.is_object())
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion context");
        if (ctx.contains("arguments")) {
            if (!ctx["arguments"].is_object())
                return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion context");
            for (auto it = ctx["arguments"].begin(); it != ctx["arguments"].end(); ++it) {
                if (!it.value().is_string())
                    return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion context");
                creq.context_arguments.emplace(it.key(), it.value().get<std::string>());
            }
        }
    }
    const completion_handler* handler = nullptr;
    const auto& ref_type = ref["type"].get_ref<const std::string&>();
    if (ref_type == "ref/prompt") {
        if (!ref.contains("name") || !ref["name"].is_string())
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion reference");
        const auto& name = ref["name"].get_ref<const std::string&>();
        const auto found = snap.prompts.find(name);
        if (found == snap.prompts.end())
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Unknown prompt reference");
        const auto& args = found->second->descriptor.arguments;
        if (std::none_of(args.begin(), args.end(), [&](const auto& a) { return a.name == creq.argument_name; }))
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Unknown prompt argument");
        creq.kind = completion_ref_kind::prompt;
        creq.target = name;
        if (const auto it = snap.prompt_completions.find(name); it != snap.prompt_completions.end())
            handler = it->second.get();
        else if (snap.fallback_completion)
            handler = snap.fallback_completion.get();
    } else if (ref_type == "ref/resource") {
        if (!ref.contains("uri") || !ref["uri"].is_string())
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion reference");
        const auto& uri_tpl = ref["uri"].get_ref<const std::string&>();
        const auto found = snap.resource_template_index.find(uri_tpl);
        if (found == snap.resource_template_index.end() ||
            !snap.resource_templates[found->second]->compiled.has_variable(creq.argument_name))
            return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Unknown resource template reference");
        creq.kind = completion_ref_kind::resource_template;
        creq.target = uri_tpl;
        if (const auto it = snap.template_completions.find(uri_tpl); it != snap.template_completions.end())
            handler = it->second.get();
        else if (snap.fallback_completion)
            handler = snap.fallback_completion.get();
    } else {
        return registry_internal::rpc_failure(req.id, error_code::invalid_params, "Invalid completion reference");
    }
    response reply; reply.id = req.id;
    if (!handler) {
        reply.result = nlohmann::json{{"completion", {{"values", nlohmann::json::array()}}}};
        return reply;
    }
    auto res = (*handler)(creq, context);
    if (!res || res->values.size() > 100 || (res->total.has_value() && *res->total < res->values.size()))
        return registry_internal::rpc_failure(req.id, error_code::internal_error, "Internal error");
    auto values = nlohmann::json::array();
    for (const auto& value : res->values) {
        auto filtered = policy.filter(req.method, value, context);
        if (!filtered) return registry_internal::rpc_failure(req.id, error_code::internal_error, "Internal error");
        values.push_back(std::move(*filtered));
    }
    nlohmann::json completion_obj = {{"values", std::move(values)}};
    if (res->total.has_value()) completion_obj["total"] = *res->total;
    if (res->has_more.has_value()) completion_obj["hasMore"] = *res->has_more;
    reply.result = nlohmann::json{{"completion", std::move(completion_obj)}};
    return reply;
}

[[nodiscard]] inline response dispatch_snapshot_request(
    const request& req, const request_context& context,
    const registry_snapshot& snap, server_policy& policy, const server_options& options,
    tool_call_outcome* outcome = nullptr) {
    if (req.method == "tools/list")
        return registry_internal::dispatch_list_page(
            req, list_method::tools, "tools", snap.tools, snap.tools_generation, options,
            [](const auto& entry) -> const auto& { return entry.second->descriptor; });
    if (req.method == "tools/call") return dispatch_tools_call(req, context, snap, policy, options, outcome);
    if (req.method == "prompts/list")
        return registry_internal::dispatch_list_page(
            req, list_method::prompts, "prompts", snap.prompts, snap.prompts_generation, options,
            [](const auto& entry) -> const auto& { return entry.second->descriptor; });
    if (req.method == "prompts/get") return dispatch_prompts_get(req, context, snap, policy, options);
    if (req.method == "resources/templates/list")
        return registry_internal::dispatch_list_page(
            req, list_method::resource_templates, "resourceTemplates",
            snap.resource_template_index, snap.resource_templates_generation, options,
            [&snap](const auto& entry) -> const auto& { return snap.resource_templates[entry.second]->descriptor; });
    if (req.method == "resources/list")
        return registry_internal::dispatch_list_page(
            req, list_method::resources, "resources", snap.resources, snap.resources_generation, options,
            [](const auto& entry) -> const auto& { return entry.second->descriptor; });
    if (req.method == "resources/read") return dispatch_resources_read(req, context, snap, policy, options);
    if (req.method == "completion/complete") return dispatch_completion(req, context, snap, policy);
    return registry_internal::rpc_failure(req.id, error_code::method_not_found, "Method not found");
}

} // namespace detail

class registry_batch {
public:
    registry_batch& register_tool(tool descriptor, tool_handler handler, schema_catalog catalog = {}) {
        ops_.emplace_back(detail::op_upsert_tool{std::move(descriptor), std::move(handler), std::move(catalog), false, {}});
        return *this;
    }
    registry_batch& register_tool(tool descriptor, tool_handler handler, tool_policy policy) {
        ops_.emplace_back(detail::op_upsert_tool{std::move(descriptor), std::move(handler), {}, false, policy});
        return *this;
    }
    registry_batch& register_tool(tool descriptor, tool_handler handler, schema_catalog catalog, tool_policy policy) {
        ops_.emplace_back(detail::op_upsert_tool{std::move(descriptor), std::move(handler), std::move(catalog), false, policy});
        return *this;
    }
    registry_batch& replace_tool(tool descriptor, tool_handler handler, schema_catalog catalog = {}) {
        ops_.emplace_back(detail::op_upsert_tool{std::move(descriptor), std::move(handler), std::move(catalog), true, {}});
        return *this;
    }
    registry_batch& replace_tool(tool descriptor, tool_handler handler, tool_policy policy) {
        ops_.emplace_back(detail::op_upsert_tool{std::move(descriptor), std::move(handler), {}, true, policy});
        return *this;
    }
    registry_batch& replace_tool(tool descriptor, tool_handler handler, schema_catalog catalog, tool_policy policy) {
        ops_.emplace_back(detail::op_upsert_tool{std::move(descriptor), std::move(handler), std::move(catalog), true, policy});
        return *this;
    }
    registry_batch& unregister_tool(std::string name) {
        ops_.emplace_back(detail::op_unregister_tool{std::move(name)});
        return *this;
    }
    registry_batch& register_resource(resource descriptor, resource_handler handler) {
        ops_.emplace_back(detail::op_upsert_resource{std::move(descriptor), std::move(handler), false});
        return *this;
    }
    registry_batch& replace_resource(resource descriptor, resource_handler handler) {
        ops_.emplace_back(detail::op_upsert_resource{std::move(descriptor), std::move(handler), true});
        return *this;
    }
    registry_batch& unregister_resource(std::string uri) {
        ops_.emplace_back(detail::op_unregister_resource{std::move(uri)});
        return *this;
    }
    registry_batch& register_resource_template(resource_template descriptor, resource_template_handler handler) {
        ops_.emplace_back(detail::op_upsert_resource_template{std::move(descriptor), std::move(handler), false});
        return *this;
    }
    registry_batch& replace_resource_template(resource_template descriptor, resource_template_handler handler) {
        ops_.emplace_back(detail::op_upsert_resource_template{std::move(descriptor), std::move(handler), true});
        return *this;
    }
    registry_batch& unregister_resource_template(std::string uri_template) {
        ops_.emplace_back(detail::op_unregister_resource_template{std::move(uri_template)});
        return *this;
    }
    registry_batch& register_prompt(prompt descriptor, prompt_handler handler) {
        ops_.emplace_back(detail::op_upsert_prompt{std::move(descriptor), std::move(handler), false});
        return *this;
    }
    registry_batch& replace_prompt(prompt descriptor, prompt_handler handler) {
        ops_.emplace_back(detail::op_upsert_prompt{std::move(descriptor), std::move(handler), true});
        return *this;
    }
    registry_batch& unregister_prompt(std::string name) {
        ops_.emplace_back(detail::op_unregister_prompt{std::move(name)});
        return *this;
    }
    registry_batch& register_prompt_completion(std::string prompt_name, completion_handler handler) {
        ops_.emplace_back(detail::op_upsert_prompt_completion{std::move(prompt_name), std::move(handler), false});
        return *this;
    }
    registry_batch& replace_prompt_completion(std::string prompt_name, completion_handler handler) {
        ops_.emplace_back(detail::op_upsert_prompt_completion{std::move(prompt_name), std::move(handler), true});
        return *this;
    }
    registry_batch& unregister_prompt_completion(std::string prompt_name) {
        ops_.emplace_back(detail::op_unregister_prompt_completion{std::move(prompt_name)});
        return *this;
    }
    registry_batch& register_resource_template_completion(std::string uri_template, completion_handler handler) {
        ops_.emplace_back(detail::op_upsert_template_completion{std::move(uri_template), std::move(handler), false});
        return *this;
    }
    registry_batch& replace_resource_template_completion(std::string uri_template, completion_handler handler) {
        ops_.emplace_back(detail::op_upsert_template_completion{std::move(uri_template), std::move(handler), true});
        return *this;
    }
    registry_batch& unregister_resource_template_completion(std::string uri_template) {
        ops_.emplace_back(detail::op_unregister_template_completion{std::move(uri_template)});
        return *this;
    }
    registry_batch& register_completion(completion_handler handler) {
        ops_.emplace_back(detail::op_upsert_fallback_completion{std::move(handler), false});
        return *this;
    }
    registry_batch& replace_completion(completion_handler handler) {
        ops_.emplace_back(detail::op_upsert_fallback_completion{std::move(handler), true});
        return *this;
    }
    registry_batch& unregister_completion() {
        ops_.emplace_back(detail::op_unregister_fallback_completion{});
        return *this;
    }

    [[nodiscard]] bool empty() const noexcept { return ops_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return ops_.size(); }

private:
    friend class server;
    std::vector<detail::registry_op> ops_;
};

} // namespace synapse

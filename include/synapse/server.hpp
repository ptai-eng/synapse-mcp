#pragma once

#include <synapse/detail/content_codec.hpp>
#include <synapse/detail/message_decoder.hpp>
#include <synapse/detail/owned_executor.hpp>
#include <synapse/detail/pagination.hpp>
#include <synapse/detail/schema_validator.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/uri.hpp>
#include <synapse/detail/uri_template.hpp>
#include <synapse/server_options.hpp>
#include <synapse/transport.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <expected>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace synapse {

namespace detail {
using server_info = ::synapse::server_info;
} // namespace detail

// Borrowed transport and captured state outlive this owner and its joined work.
// One owner waits at a time. Destruction can wait for noncooperative callbacks.
class server {
public:
    using server_info = ::synapse::server_info;
    template<class Transport>
    explicit server(Transport& transport, server_info info = {}, server_options options = {})
        : info_(std::move(info)), options_(std::move(options)),
          transport_start_([&transport](auto cb, auto close) { return transport.start(std::move(cb), std::move(close)); }),
          transport_send_([&transport](const auto& wire) { return transport.send(wire); }),
          transport_stop_([&transport] { transport.stop(); }),
          transport_wait_([&transport] { return transport.wait(); }),
          transport_wait_for_([&transport](auto timeout) { return transport.wait_for(timeout); }),
          transport_frame_limit_([&transport] {
              if constexpr (requires { transport.max_encoded_frame_bytes(); })
                  return static_cast<std::size_t>(transport.max_encoded_frame_bytes());
              else return stdio_options{}.max_frame_bytes;
          }) {}
    server(const server&) = delete;
    server& operator=(const server&) = delete;
    server(server&&) = delete;
    server& operator=(server&&) = delete;
    ~server() { stop(); (void)wait(); }

    std::expected<void, sdk_error> register_tool(tool descriptor, tool_handler handler) {
        return register_tool(std::move(descriptor), std::move(handler), schema_catalog{});
    }
    std::expected<void, sdk_error> register_tool(tool descriptor, tool_handler handler,
                                                 const schema_catalog& catalog) {
        std::lock_guard lock(mutex_);
        if (state_ != lifecycle::configuring) return local_error("Registration is frozen");
        if (!handler || descriptor.name.empty() || !detail::server_policy::valid_text(descriptor.name) ||
            !detail::server_policy::valid_text(descriptor.description) ||
            !detail::valid_optional_text(descriptor.title) ||
            !detail::valid_tool_annotations(descriptor.annotations) ||
            !detail::valid_icons(descriptor.icons, options_.max_icon_data_bytes) ||
            tools_.contains(descriptor.name) ||
            !detail::valid_schema_object_root(descriptor.inputSchema))
            return schema_error("Invalid tool descriptor");
        auto validator = detail::compile_schema(descriptor.inputSchema, catalog);
        if (!validator) return std::unexpected(validator.error());
        std::optional<detail::compiled_schema> output_validator;
        if (descriptor.outputSchema.has_value()) {
            if (!detail::valid_schema_object_root(*descriptor.outputSchema))
                return schema_error("Invalid tool output schema");
            auto compiled_output = detail::compile_schema(*descriptor.outputSchema, catalog);
            if (!compiled_output) return std::unexpected(compiled_output.error());
            output_validator.emplace(std::move(*compiled_output));
        }
        auto key = descriptor.name;
        tools_.emplace(std::move(key), registered_tool{
            std::move(descriptor), std::move(handler),
            std::move(*validator), std::move(output_validator)});
        return {};
    }
    std::expected<void, sdk_error> register_resource(resource descriptor, resource_handler handler) {
        std::lock_guard lock(mutex_);
        if (state_ != lifecycle::configuring) return local_error("Registration is frozen");
        if (!handler || !detail::valid_resource_uri(descriptor.uri) || descriptor.name.empty() ||
            !detail::server_policy::valid_text(descriptor.name) ||
            !detail::server_policy::valid_text(descriptor.description) ||
            (descriptor.mimeType && !detail::valid_mime_type(*descriptor.mimeType)) ||
            !detail::valid_optional_text(descriptor.title) ||
            !detail::valid_optional_content_annotations(descriptor.annotations) ||
            !detail::valid_icons(descriptor.icons, options_.max_icon_data_bytes) ||
            resources_.contains(descriptor.uri))
            return local_error("Invalid resource descriptor");
        auto key = descriptor.uri;
        resources_.emplace(std::move(key), registered_resource{std::move(descriptor), std::move(handler)});
        return {};
    }
    std::expected<void, sdk_error> register_resource_template(resource_template descriptor,
                                                              resource_template_handler handler) {
        std::lock_guard lock(mutex_);
        if (state_ != lifecycle::configuring) return local_error("Registration is frozen");
        if (!handler || descriptor.name.empty() ||
            !detail::server_policy::valid_text(descriptor.name) ||
            !detail::server_policy::valid_text(descriptor.description) ||
            (descriptor.mimeType && !detail::valid_mime_type(*descriptor.mimeType)) ||
            !detail::valid_optional_text(descriptor.title) ||
            !detail::valid_optional_content_annotations(descriptor.annotations) ||
            !detail::valid_icons(descriptor.icons, options_.max_icon_data_bytes) ||
            resource_template_index_.contains(descriptor.uriTemplate))
            return schema_error("Invalid resource template descriptor");
        auto compiled = detail::compile_uri_template(descriptor.uriTemplate);
        if (!compiled) return std::unexpected(compiled.error());
        const std::size_t index = resource_templates_.size();
        auto key = descriptor.uriTemplate;
        resource_templates_.reserve(index + 1);
        resource_template_index_.emplace(std::move(key), index);
        resource_templates_.push_back(registered_resource_template{
            std::move(descriptor), std::move(handler), std::move(*compiled)});
        return {};
    }
    std::expected<void, sdk_error> register_prompt(prompt descriptor, prompt_handler handler) {
        std::lock_guard lock(mutex_);
        if (state_ != lifecycle::configuring) return local_error("Registration is frozen");
        if (!handler || descriptor.name.empty() || !detail::server_policy::valid_text(descriptor.name) ||
            !detail::server_policy::valid_text(descriptor.description) ||
            !detail::valid_optional_text(descriptor.title) ||
            !detail::valid_icons(descriptor.icons, options_.max_icon_data_bytes) ||
            prompts_.contains(descriptor.name))
            return local_error("Invalid prompt descriptor");
        std::map<std::string, bool> names;
        for (const auto& argument : descriptor.arguments)
            if (argument.name.empty() || !detail::server_policy::valid_text(argument.name) ||
                !detail::server_policy::valid_text(argument.description) ||
                !detail::valid_optional_text(argument.title) ||
                !names.emplace(argument.name, argument.required).second)
                return local_error("Invalid prompt descriptor");
        auto key = descriptor.name;
        prompts_.emplace(std::move(key), registered_prompt{std::move(descriptor), std::move(handler)});
        return {};
    }
    std::expected<void, sdk_error> register_prompt_completion(std::string prompt_name,
                                                              completion_handler handler) {
        std::lock_guard lock(mutex_);
        if (state_ != lifecycle::configuring) return local_error("Registration is frozen");
        if (!handler || !prompts_.contains(prompt_name) || prompt_completions_.contains(prompt_name))
            return local_error("Invalid prompt completion registration");
        prompt_completions_.emplace(std::move(prompt_name), std::move(handler));
        return {};
    }
    std::expected<void, sdk_error> register_resource_template_completion(std::string uri_template,
                                                                         completion_handler handler) {
        std::lock_guard lock(mutex_);
        if (state_ != lifecycle::configuring) return local_error("Registration is frozen");
        if (!handler || !resource_template_index_.contains(uri_template) ||
            template_completions_.contains(uri_template))
            return local_error("Invalid resource template completion registration");
        template_completions_.emplace(std::move(uri_template), std::move(handler));
        return {};
    }
    std::expected<void, sdk_error> register_completion(completion_handler handler) {
        std::lock_guard lock(mutex_);
        if (state_ != lifecycle::configuring) return local_error("Registration is frozen");
        if (!handler || fallback_completion_) return local_error("Invalid completion registration");
        fallback_completion_ = std::move(handler);
        return {};
    }
    std::expected<void, sdk_error> start() {
        {
            std::lock_guard lock(mutex_);
            if (state_ != lifecycle::configuring) return local_error("Server already started or stopped");
            state_ = lifecycle::starting;
            if (options_.max_icon_data_bytes == 0 || options_.max_binary_content_bytes == 0 ||
                !detail::valid_server_info(info_, options_.max_icon_data_bytes) ||
                !detail::valid_optional_text(options_.instructions) ||
                (options_.list_page_size.has_value() && *options_.list_page_size == 0) ||
                !options_.max_pending_requests || !options_.tool_burst ||
                !std::isfinite(options_.tool_requests_per_second) ||
                options_.tool_requests_per_second <= 0 || !options_.now) {
                state_ = lifecycle::stopped;
                return local_error("Invalid server limits");
            }
        }
        try {
            auto executor = std::make_unique<detail::owned_executor>(options_.max_pending_requests);
            const bool interrupted = [&] {
                std::lock_guard lock(mutex_);
                executor_ = std::move(executor);
                return state_ != lifecycle::starting;
            }();
            if (interrupted) { stop(); (void)wait(); return local_error("Server stopped during startup"); }
            auto result = transport_start_([this](const auto& wire) {
                callback_scope scope(this);
                try { receive(wire); } catch (...) { stop(); }
            }, [this](close_reason) { callback_scope scope(this); stop(); });
            if (!result) { stop(); (void)wait(); return result; }
            const bool stopped_during_start = [&] {
                std::lock_guard lock(mutex_);
                const bool changed = state_ != lifecycle::starting;
                if (!changed) state_ = lifecycle::running;
                return changed;
            }();
            if (stopped_during_start) { stop(); (void)wait(); return local_error("Server stopped during startup"); }
            return {};
        } catch (...) {
            stop(); (void)wait();
            return std::unexpected(sdk_error{sdk_errc::resource_exhausted, "Cannot start server work"});
        }
    }
    void stop() noexcept {
        const auto executor = [&]() noexcept -> std::optional<detail::owned_executor*> {
            std::lock_guard lock(mutex_);
            if (state_ == lifecycle::stopped) return std::nullopt;
            state_ = lifecycle::stopping;
            protocol_ = connection::closing;
            for (auto& op : inflight_) op->cancelled = true;
            return executor_.get();
        }();
        if (!executor) return;
        if (*executor) { callback_scope scope(this); (*executor)->stop(); }
        transport_stop_(); // A close callback may synchronously reenter stop.
    }
    std::expected<void, sdk_error> wait() {
        if (callback_scope::contains(this)) return local_error("Cannot wait inside SDK callback");
        if (auto result = transport_wait_(); !result) return result;
        auto* const executor = [&]() noexcept {
            std::lock_guard lock(mutex_);
            return executor_.get();
        }();
        if (executor) if (auto result = executor->wait(); !result) return result;
        { std::lock_guard lock(mutex_); state_ = lifecycle::stopped; }
        return {};
    }
    std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) {
        if (callback_scope::contains(this)) return std::unexpected(local_error("Cannot wait inside SDK callback").error());
        const auto deadline = std::chrono::steady_clock::now() + (std::max)(timeout, std::chrono::milliseconds::zero());
        auto transport = transport_wait_for_(timeout);
        if (!transport || !*transport) return transport;
        auto* const executor = [&]() noexcept {
            std::lock_guard lock(mutex_);
            return executor_.get();
        }();
        if (executor) {
            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            auto result = executor->wait_for((std::max)(remaining, std::chrono::milliseconds::zero()));
            if (!result || !*result) return result;
        }
        { std::lock_guard lock(mutex_); state_ = lifecycle::stopped; }
        return true;
    }
private:
    enum class lifecycle { configuring, starting, running, stopping, stopped };
    enum class connection { await_initialize, await_initialized, ready, closing };
    struct registered_tool {
        tool descriptor;
        tool_handler handler;
        detail::compiled_schema validator;
        std::optional<detail::compiled_schema> output_validator;
    };
    struct registered_resource { resource descriptor; resource_handler handler; };
    struct registered_resource_template {
        resource_template descriptor;
        resource_template_handler handler;
        detail::compiled_uri_template compiled;
    };
    struct registered_prompt { prompt descriptor; prompt_handler handler; };
    struct operation { json_rpc_id id; bool cancelled = false; };
    struct completion {
        server* owner; std::shared_ptr<operation> op;
        ~completion() { owner->complete(op); }
    };
    struct callback_scope {
        server* owner;
        callback_scope* previous;
        explicit callback_scope(server* value) noexcept : owner(value), previous(active_) { active_ = this; }
        ~callback_scope() { active_ = previous; }
        callback_scope(const callback_scope&) = delete;
        callback_scope& operator=(const callback_scope&) = delete;
        static bool contains(const server* value) noexcept {
            for (auto* scope = active_; scope; scope = scope->previous) {
                if (scope->owner == value) return true;
            }
            return false;
        }
    };
    inline static thread_local callback_scope* active_ = nullptr;
    server_info info_;
    server_options options_;
    detail::server_policy policy_{options_};
    std::function<std::expected<void, sdk_error>(stdio_transport::message_callback, stdio_transport::close_callback)> transport_start_;
    std::function<std::expected<void, sdk_error>(const nlohmann::json&)> transport_send_;
    std::function<void()> transport_stop_;
    std::function<std::expected<void, sdk_error>()> transport_wait_;
    std::function<std::expected<bool, sdk_error>(std::chrono::milliseconds)> transport_wait_for_;
    std::function<std::size_t()> transport_frame_limit_;
    std::mutex mutex_;
    lifecycle state_ = lifecycle::configuring;
    connection protocol_ = connection::await_initialize;
    std::map<std::string, registered_resource> resources_;
    std::vector<registered_resource_template> resource_templates_;
    std::map<std::string, std::size_t> resource_template_index_;
    std::map<std::string, registered_prompt> prompts_;
    std::map<std::string, registered_tool> tools_;
    std::map<std::string, completion_handler> prompt_completions_;
    std::map<std::string, completion_handler> template_completions_;
    completion_handler fallback_completion_;
    std::vector<std::shared_ptr<operation>> inflight_;
    std::unique_ptr<detail::owned_executor> executor_;

    static std::expected<void, sdk_error> local_error(const char* message) {
        return std::unexpected(sdk_error{sdk_errc::invalid_state, message});
    }
    static std::expected<void, sdk_error> schema_error(const char* message) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema, message});
    }
    static response failure(json_rpc_id id, int code, const char* message) {
        response reply; reply.id = std::move(id); reply.err = error{code, message}; return reply;
    }
    static response failure(json_rpc_id id, error_code code, const char* message) {
        return failure(std::move(id), static_cast<int>(code), message);
    }
    static response tool_failure(json_rpc_id id) {
        response reply; reply.id = std::move(id);
        reply.result = nlohmann::json{{"content", nlohmann::json::array({{{"type", "text"}, {"text", "Tool output rejected"}}})}, {"isError", true}};
        return reply;
    }
    bool has_completions() const noexcept {
        return static_cast<bool>(fallback_completion_) ||
               !prompt_completions_.empty() || !template_completions_.empty();
    }
    void complete(const std::shared_ptr<operation>& op) noexcept {
        std::lock_guard lock(mutex_); std::erase(inflight_, op);
    }
    // Every response, including reader-side control/admission errors, passes
    // the same final encoded-frame check while the server mutex is held.
    bool emit(response reply, std::string_view method = {}) {
        const auto limit = transport_frame_limit_();
        auto wire = nlohmann::json(reply);
        bool failed_initialization = false;
        if (!detail::server_policy::frame_fits(wire, limit)) {
            failed_initialization = method == "initialize" && reply.result.has_value();
            if (method == "tools/call" && reply.result) reply = tool_failure(reply.id);
            else reply = failure(reply.id, error_code::internal_error, "Internal error");
            wire = nlohmann::json(reply);
            if (!detail::server_policy::frame_fits(wire, limit)) return false;
        }
        // A sanitized initialization error cannot establish a session. Send
        // the bounded error, then let receive stop outside the server mutex.
        return transport_send_(wire).has_value() && !failed_initialization;
    }
    bool serving() const noexcept { return state_ == lifecycle::starting || state_ == lifecycle::running; }

    void receive(const nlohmann::json& wire) {
        auto decoded = detail::decode_message(wire);
        if (!decoded) {
            if (wire.is_object() && wire.contains("method") && !wire.contains("id")) return;
            bool ok = true;
            { std::lock_guard lock(mutex_); if (serving()) ok = emit(decoded.error()); }
            if (!ok) stop();
            return;
        }
        if (auto* note = std::get_if<notification>(&*decoded)) { notify(*note); return; }
        auto* req = std::get_if<request>(&*decoded);
        if (!req) return;
        std::shared_ptr<operation> op;
        std::optional<progress_token> progress;
        bool close = false;
        {
            std::lock_guard lock(mutex_);
            if (!serving() || protocol_ == connection::closing) return;
            if (std::any_of(inflight_.begin(), inflight_.end(), [&](const auto& item) { return detail::same_request_id(item->id, req->id); })) {
                (void)emit(failure(nullptr, error_code::invalid_request, "Duplicate in-flight request ID"));
                protocol_ = connection::closing; close = true;
            } else if (req->method == "ping") {
                response reply;
                reply.id = req->id;
                reply.result = nlohmann::json::object();
                close = !emit(std::move(reply), req->method);
            } else if (req->method == "initialize") {
                close = !emit(initialize(*req), req->method);
            } else if (protocol_ != connection::ready) {
                close = !emit(failure(req->id, error_code::invalid_request, "Server is not initialized"));
            } else if (auto parsed = detail::parse_progress_token(req->params);
                       parsed.status == detail::progress_token_status::invalid) {
                close = !emit(failure(req->id, error_code::invalid_params, "Invalid progress token"), req->method);
            } else {
                progress = std::move(parsed.token);
                op = std::make_shared<operation>(req->id);
                inflight_.push_back(op);
            }
        }
        if (close) { stop(); return; }
        if (!op) return;
        // Capture destruction retires IDs even for discarded queued work.
        // Executor capture destructors never run under the server mutex.
        auto done = std::make_shared<completion>(this, op);
        auto queued = executor_->enqueue(req->id, std::move(progress),
            [this, req = *req, op, done](const request_context& context) {
                callback_scope scope(this);
                { std::lock_guard lock(mutex_); if (op->cancelled || !serving()) return; }
                auto reply = [&] {
                    try { return application(req, context); }
                    catch (...) { return failure(req.id, error_code::internal_error, "Internal error"); }
                }();
                bool ok = true;
                {
                    // Cancellation and writer admission serialize on this lock.
                    std::lock_guard lock(mutex_);
                    if (!op->cancelled && serving()) ok = emit(std::move(reply), req.method);
                }
                if (!ok) stop();
            });
        if (!queued) {
            bool ok = true;
            {
                std::lock_guard lock(mutex_);
                if (!op->cancelled && serving()) {
                    auto reply = failure(req->id, -32052, "Request queue is full");
                    reply.err->data = nlohmann::json{{"reason", "queue_full"}};
                    ok = emit(std::move(reply));
                }
            }
            if (!ok) stop();
        }
    }
    response initialize(const request& req) {
        if (protocol_ != connection::await_initialize) return failure(req.id, error_code::invalid_request, "Initialization already attempted");
        if (!req.params || !req.params->is_object()) return failure(req.id, error_code::invalid_params, "Invalid initialize parameters");
        const auto& p = *req.params;
        if (!p.contains("protocolVersion") || !p["protocolVersion"].is_string() ||
            !p.contains("capabilities") || !p["capabilities"].is_object() || !p.contains("clientInfo") || !p["clientInfo"].is_object() ||
            !p["clientInfo"].contains("name") || !p["clientInfo"]["name"].is_string() ||
            !p["clientInfo"].contains("version") || !p["clientInfo"]["version"].is_string())
            return failure(req.id, error_code::invalid_params, "Invalid initialize parameters");
        nlohmann::json capabilities = nlohmann::json::object();
        if (!prompts_.empty()) capabilities["prompts"] = nlohmann::json::object();
        if (!resources_.empty() || !resource_templates_.empty()) capabilities["resources"] = nlohmann::json::object();
        if (!tools_.empty()) capabilities["tools"] = nlohmann::json::object();
        if (has_completions()) capabilities["completions"] = nlohmann::json::object();
        response reply; reply.id = req.id;
        reply.result = nlohmann::json{{"protocolVersion", "2025-11-25"}, {"capabilities", std::move(capabilities)},
            {"serverInfo", nlohmann::json(info_)}};
        if (options_.instructions.has_value()) (*reply.result)["instructions"] = *options_.instructions;
        protocol_ = connection::await_initialized;
        return reply;
    }
    void notify(const notification& note) {
        std::shared_ptr<operation> cancelled;
        {
            std::lock_guard lock(mutex_);
            if (!serving()) return;
            if (note.method == "notifications/initialized") {
                if (protocol_ == connection::await_initialized && (!note.params || note.params->is_object())) protocol_ = connection::ready;
            } else if (note.method == "notifications/cancelled" && note.params && note.params->is_object() &&
                note.params->contains("requestId") && detail::is_request_id((*note.params)["requestId"]) &&
                (!note.params->contains("reason") || (*note.params)["reason"].is_string())) {
                auto id = detail::read_json_rpc_id((*note.params)["requestId"]);
                for (const auto& op : inflight_) if (detail::same_request_id(op->id, id)) { op->cancelled = true; cancelled = op; break; }
            }
        }
        if (cancelled) { callback_scope scope(this); executor_->cancel(cancelled->id); }
    }
    template<class Map, class Emit>
    response list_page(const request& req, detail::list_method method, const char* field,
                       const Map& items, Emit&& emit_item) const {
        std::optional<std::string_view> cursor;
        if (req.params) {
            if (!req.params->is_object()) return failure(req.id, error_code::invalid_params, "Invalid list parameters");
            if (req.params->contains("cursor")) {
                if (!(*req.params)["cursor"].is_string())
                    return failure(req.id, error_code::invalid_params, "Invalid pagination cursor");
                cursor = (*req.params)["cursor"].get_ref<const std::string&>();
            }
        }
        auto slice = detail::paginate_static(items.size(), options_.list_page_size, cursor, method);
        if (!slice) return failure(req.id, error_code::invalid_params, "Invalid pagination cursor");
        auto out = nlohmann::json::array();
        auto it = items.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(slice->begin));
        for (std::size_t i = slice->begin; i < slice->end; ++i, ++it) out.push_back(emit_item(*it));
        response reply; reply.id = req.id;
        reply.result = nlohmann::json{{field, std::move(out)}};
        if (slice->next_cursor) (*reply.result)["nextCursor"] = std::move(*slice->next_cursor);
        return reply;
    }
    response handle_tools_call(const request& req, const request_context& context) {
        if (!req.params || !req.params->is_object() || !req.params->contains("name") || !(*req.params)["name"].is_string() ||
            (req.params->contains("arguments") && !(*req.params)["arguments"].is_object()))
            return failure(req.id, error_code::invalid_params, "Invalid tool parameters");
        const auto found = tools_.find((*req.params)["name"].get_ref<const std::string&>());
        if (found == tools_.end()) return failure(req.id, error_code::invalid_params, "Unknown tool");
        if (!policy_.allow(found->first, context)) {
            auto denied = failure(req.id, -32050, "Access denied");
            denied.err->data = nlohmann::json{{"reason", "access_denied"}};
            return denied;
        }
        if (!policy_.consume()) {
            auto limited = failure(req.id, -32051, "Rate limited");
            limited.err->data = nlohmann::json{{"reason", "rate_limited"}};
            return limited;
        }
        auto arguments = req.params->value("arguments", nlohmann::json::object());
        auto valid = found->second.validator.validate(arguments);
        if (!valid) {
            if (valid.error().kind != detail::validation_failure_kind::instance_mismatch)
                return failure(req.id, error_code::internal_error, "Internal error");
            std::string message = "Tool arguments do not match schema";
            const auto& instance_pointer = valid.error().instance_pointer;
            const auto& schema_pointer = valid.error().schema_pointer;
            if (!instance_pointer.empty() && !schema_pointer.empty())
                message += " (instance: " + instance_pointer + ", schema: " + schema_pointer + ")";
            else if (!instance_pointer.empty())
                message += " (instance: " + instance_pointer + ")";
            else if (!schema_pointer.empty())
                message += " (schema: " + schema_pointer + ")";
            auto text = policy_.filter(req.method, message, context);
            if (!text) return tool_failure(req.id);
            response reply; reply.id = req.id;
            reply.result = nlohmann::json{{"content", nlohmann::json::array({{{"type", "text"}, {"text", std::move(*text)}}})}, {"isError", true}};
            return reply;
        }
        auto result = found->second.handler(arguments, context);
        response reply; reply.id = req.id;
        if (!result) {
            auto filtered = policy_.filter(req.method, result.error().public_message, context);
            if (!filtered) return tool_failure(req.id);
            reply.result = nlohmann::json{{"content", nlohmann::json::array({{{"type", "text"}, {"text", std::move(*filtered)}}})}, {"isError", true}};
            return reply;
        }
        auto encoded = detail::encode_tool_success(*result, found->second.output_validator, policy_, options_, context);
        if (!encoded) return tool_failure(req.id);
        reply.result = std::move(*encoded);
        return reply;
    }
    response handle_prompts_get(const request& req, const request_context& context) const {
        if (!req.params || !req.params->is_object() || !req.params->contains("name") || !(*req.params)["name"].is_string() ||
            (req.params->contains("arguments") && !(*req.params)["arguments"].is_object()))
            return failure(req.id, error_code::invalid_params, "Invalid prompt parameters");
        const auto found = prompts_.find((*req.params)["name"].get_ref<const std::string&>());
        if (found == prompts_.end()) return failure(req.id, error_code::invalid_params, "Unknown prompt");
        const auto arguments = req.params->value("arguments", nlohmann::json::object());
        std::map<std::string, std::string> values;
        for (auto it = arguments.begin(); it != arguments.end(); ++it) {
            const auto& descriptors = found->second.descriptor.arguments;
            if (!it.value().is_string() || std::none_of(descriptors.begin(), descriptors.end(),
                [&](const auto& argument) { return argument.name == it.key(); }))
                return failure(req.id, error_code::invalid_params, "Invalid prompt arguments");
            values.emplace(it.key(), it.value().get<std::string>());
        }
        for (const auto& argument : found->second.descriptor.arguments)
            if (argument.required && !values.contains(argument.name))
                return failure(req.id, error_code::invalid_params, "Invalid prompt arguments");
        auto result = found->second.handler(values, context);
        if (!result) return failure(req.id, error_code::internal_error, "Internal error");
        auto messages = nlohmann::json::array();
        for (const auto& message : result->messages) {
            if (message.role != prompt_role::user && message.role != prompt_role::assistant)
                return failure(req.id, error_code::internal_error, "Internal error");
            auto content = detail::encode_content_block(message.content, req.method, policy_, options_, context);
            if (!content) return failure(req.id, error_code::internal_error, "Internal error");
            messages.push_back({{"role", message.role == prompt_role::user ? "user" : "assistant"},
                                {"content", std::move(*content)}});
        }
        response reply; reply.id = req.id;
        reply.result = nlohmann::json{{"messages", std::move(messages)}};
        if (result->description) {
            auto description = policy_.filter(req.method, *result->description, context);
            if (!description) return failure(req.id, error_code::internal_error, "Internal error");
            (*reply.result)["description"] = std::move(*description);
        }
        return reply;
    }
    response encode_resource_reply(const request& req, const std::string& uri,
                                   const std::optional<std::string>& fallback_mime,
                                   const std::expected<resource_result, handler_error>& result,
                                   const request_context& context) const {
        if (!result || result->contents.empty())
            return failure(req.id, error_code::internal_error, "Internal error");
        auto contents = nlohmann::json::array();
        for (const auto& rc : result->contents) {
            auto encoded = detail::encode_resource_contents(
                rc, uri, fallback_mime, req.method, policy_, options_, context);
            if (!encoded) return failure(req.id, error_code::internal_error, "Internal error");
            contents.push_back(std::move(*encoded));
        }
        response reply; reply.id = req.id;
        reply.result = nlohmann::json{{"contents", std::move(contents)}};
        return reply;
    }
    response handle_resources_read(const request& req, const request_context& context) const {
        if (!req.params || !req.params->is_object() || !req.params->contains("uri") ||
            !(*req.params)["uri"].is_string())
            return failure(req.id, error_code::invalid_params, "Invalid resource parameters");
        const auto& uri = (*req.params)["uri"].get_ref<const std::string&>();
        if (!detail::valid_resource_uri(uri))
            return failure(req.id, error_code::invalid_params, "Invalid resource parameters");
        if (const auto found = resources_.find(uri); found != resources_.end())
            return encode_resource_reply(req, uri, found->second.descriptor.mimeType,
                                         found->second.handler(context), context);
        for (const auto& entry : resource_templates_)
            if (auto vars = entry.compiled.match(uri))
                return encode_resource_reply(req, uri, entry.descriptor.mimeType,
                                             entry.handler(uri, *vars, context), context);
        return failure(req.id, -32002, "Resource not found");
    }
    response handle_completion(const request& req, const request_context& context) const {
        if (!has_completions()) return failure(req.id, error_code::method_not_found, "Method not found");
        if (!req.params || !req.params->is_object() ||
            !req.params->contains("ref") || !(*req.params)["ref"].is_object() ||
            !req.params->contains("argument") || !(*req.params)["argument"].is_object())
            return failure(req.id, error_code::invalid_params, "Invalid completion parameters");
        const auto& ref = (*req.params)["ref"];
        const auto& arg = (*req.params)["argument"];
        if (!ref.contains("type") || !ref["type"].is_string() ||
            !arg.contains("name") || !arg["name"].is_string() ||
            !arg.contains("value") || !arg["value"].is_string())
            return failure(req.id, error_code::invalid_params, "Invalid completion parameters");
        completion_request creq{};
        creq.argument_name = arg["name"].get<std::string>();
        creq.argument_value = arg["value"].get<std::string>();
        if (req.params->contains("context")) {
            const auto& ctx = (*req.params)["context"];
            if (!ctx.is_object())
                return failure(req.id, error_code::invalid_params, "Invalid completion context");
            if (ctx.contains("arguments")) {
                if (!ctx["arguments"].is_object())
                    return failure(req.id, error_code::invalid_params, "Invalid completion context");
                for (auto it = ctx["arguments"].begin(); it != ctx["arguments"].end(); ++it) {
                    if (!it.value().is_string())
                        return failure(req.id, error_code::invalid_params, "Invalid completion context");
                    creq.context_arguments.emplace(it.key(), it.value().get<std::string>());
                }
            }
        }
        const completion_handler* handler = nullptr;
        const auto& ref_type = ref["type"].get_ref<const std::string&>();
        if (ref_type == "ref/prompt") {
            if (!ref.contains("name") || !ref["name"].is_string())
                return failure(req.id, error_code::invalid_params, "Invalid completion reference");
            const auto& name = ref["name"].get_ref<const std::string&>();
            const auto found = prompts_.find(name);
            if (found == prompts_.end())
                return failure(req.id, error_code::invalid_params, "Unknown prompt reference");
            const auto& args = found->second.descriptor.arguments;
            if (std::none_of(args.begin(), args.end(),
                             [&](const auto& a) { return a.name == creq.argument_name; }))
                return failure(req.id, error_code::invalid_params, "Unknown prompt argument");
            creq.kind = completion_ref_kind::prompt;
            creq.target = name;
            if (const auto it = prompt_completions_.find(name); it != prompt_completions_.end())
                handler = &it->second;
            else if (fallback_completion_)
                handler = &fallback_completion_;
        } else if (ref_type == "ref/resource") {
            if (!ref.contains("uri") || !ref["uri"].is_string())
                return failure(req.id, error_code::invalid_params, "Invalid completion reference");
            const auto& uri_tpl = ref["uri"].get_ref<const std::string&>();
            const auto found = resource_template_index_.find(uri_tpl);
            if (found == resource_template_index_.end() ||
                !resource_templates_[found->second].compiled.has_variable(creq.argument_name))
                return failure(req.id, error_code::invalid_params, "Unknown resource template reference");
            creq.kind = completion_ref_kind::resource_template;
            creq.target = uri_tpl;
            if (const auto it = template_completions_.find(uri_tpl); it != template_completions_.end())
                handler = &it->second;
            else if (fallback_completion_)
                handler = &fallback_completion_;
        } else {
            return failure(req.id, error_code::invalid_params, "Invalid completion reference");
        }
        response reply; reply.id = req.id;
        if (!handler) {
            reply.result = nlohmann::json{{"completion", {{"values", nlohmann::json::array()}}}};
            return reply;
        }
        auto res = (*handler)(creq, context);
        if (!res || res->values.size() > 100 ||
            (res->total.has_value() && *res->total < res->values.size()))
            return failure(req.id, error_code::internal_error, "Internal error");
        auto values = nlohmann::json::array();
        for (const auto& value : res->values) {
            auto filtered = policy_.filter(req.method, value, context);
            if (!filtered) return failure(req.id, error_code::internal_error, "Internal error");
            values.push_back(std::move(*filtered));
        }
        nlohmann::json completion_obj = {{"values", std::move(values)}};
        if (res->total.has_value()) completion_obj["total"] = *res->total;
        if (res->has_more.has_value()) completion_obj["hasMore"] = *res->has_more;
        reply.result = nlohmann::json{{"completion", std::move(completion_obj)}};
        return reply;
    }
    response application(const request& req, const request_context& context) {
        if (req.method == "tools/list")
            return list_page(req, detail::list_method::tools, "tools", tools_,
                             [](const auto& entry) -> const auto& { return entry.second.descriptor; });
        if (req.method == "tools/call") return handle_tools_call(req, context);
        if (req.method == "prompts/list")
            return list_page(req, detail::list_method::prompts, "prompts", prompts_,
                             [](const auto& entry) -> const auto& { return entry.second.descriptor; });
        if (req.method == "prompts/get") return handle_prompts_get(req, context);
        if (req.method == "resources/templates/list")
            return list_page(req, detail::list_method::resource_templates, "resourceTemplates",
                             resource_template_index_,
                             [this](const auto& entry) -> const auto& { return resource_templates_[entry.second].descriptor; });
        if (req.method == "resources/list")
            return list_page(req, detail::list_method::resources, "resources", resources_,
                             [](const auto& entry) -> const auto& { return entry.second.descriptor; });
        if (req.method == "resources/read") return handle_resources_read(req, context);
        if (req.method == "completion/complete") return handle_completion(req, context);
        return failure(req.id, error_code::method_not_found, "Method not found");
    }
};
} // namespace synapse

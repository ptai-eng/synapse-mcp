#pragma once

#include <synapse/detail/content_codec.hpp>
#include <synapse/detail/message_decoder.hpp>
#include <synapse/detail/notifications.hpp>
#include <synapse/detail/owned_executor.hpp>
#include <synapse/detail/registry.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/uri.hpp>
#include <synapse/server_options.hpp>
#include <synapse/transport.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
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
          }),
          snapshot_(std::make_shared<const detail::registry_snapshot>()),
          active_log_level_(options_.default_log_level) {}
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
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_tool_upsert(staged, delta, std::move(descriptor),
                std::move(handler), catalog, false, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> replace_tool(tool descriptor, tool_handler handler) {
        return replace_tool(std::move(descriptor), std::move(handler), schema_catalog{});
    }
    std::expected<void, sdk_error> replace_tool(tool descriptor, tool_handler handler,
                                                const schema_catalog& catalog) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_tool_upsert(staged, delta, std::move(descriptor),
                std::move(handler), catalog, true, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> unregister_tool(std::string_view name) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_tool_unregister(staged, delta, name);
        });
    }
    std::expected<void, sdk_error> register_resource(resource descriptor, resource_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_resource_upsert(staged, delta, std::move(descriptor),
                std::move(handler), false, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> replace_resource(resource descriptor, resource_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_resource_upsert(staged, delta, std::move(descriptor),
                std::move(handler), true, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> unregister_resource(std::string_view uri) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_resource_unregister(staged, delta, uri);
        });
    }
    std::expected<void, sdk_error> register_resource_template(resource_template descriptor,
                                                              resource_template_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_resource_template_upsert(staged, delta, std::move(descriptor),
                std::move(handler), false, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> replace_resource_template(resource_template descriptor,
                                                             resource_template_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_resource_template_upsert(staged, delta, std::move(descriptor),
                std::move(handler), true, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> unregister_resource_template(std::string_view uri_template) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_resource_template_unregister(staged, delta, uri_template);
        });
    }
    std::expected<void, sdk_error> register_prompt(prompt descriptor, prompt_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_prompt_upsert(staged, delta, std::move(descriptor),
                std::move(handler), false, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> replace_prompt(prompt descriptor, prompt_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_prompt_upsert(staged, delta, std::move(descriptor),
                std::move(handler), true, options_.max_icon_data_bytes);
        });
    }
    std::expected<void, sdk_error> unregister_prompt(std::string_view name) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_prompt_unregister(staged, delta, name);
        });
    }
    std::expected<void, sdk_error> register_prompt_completion(std::string prompt_name,
                                                              completion_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_prompt_completion_upsert(staged, std::move(prompt_name), std::move(handler), false);
        });
    }
    std::expected<void, sdk_error> replace_prompt_completion(std::string prompt_name,
                                                             completion_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_prompt_completion_upsert(staged, std::move(prompt_name), std::move(handler), true);
        });
    }
    std::expected<void, sdk_error> unregister_prompt_completion(std::string_view prompt_name) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_prompt_completion_unregister(staged, prompt_name);
        });
    }
    std::expected<void, sdk_error> register_resource_template_completion(std::string uri_template,
                                                                         completion_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_template_completion_upsert(staged, std::move(uri_template), std::move(handler), false);
        });
    }
    std::expected<void, sdk_error> replace_resource_template_completion(std::string uri_template,
                                                                        completion_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_template_completion_upsert(staged, std::move(uri_template), std::move(handler), true);
        });
    }
    std::expected<void, sdk_error> unregister_resource_template_completion(std::string_view uri_template) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_template_completion_unregister(staged, uri_template);
        });
    }
    std::expected<void, sdk_error> register_completion(completion_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_fallback_completion_upsert(staged, std::move(handler), false);
        });
    }
    std::expected<void, sdk_error> replace_completion(completion_handler handler) {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_fallback_completion_upsert(staged, std::move(handler), true);
        });
    }
    std::expected<void, sdk_error> unregister_completion() {
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta&) {
            return detail::apply_fallback_completion_unregister(staged);
        });
    }
    std::expected<void, sdk_error> update_registry(registry_batch batch) {
        if (batch.empty()) {
            std::lock_guard lock(mutex_);
            if (!mutable_state()) return local_error("Server is stopping or stopped");
            return {};
        }
        return commit_mutation([&](detail::registry_snapshot& staged, detail::registry_delta& delta) {
            return detail::apply_registry_ops(staged, delta, std::move(batch.ops_), options_.max_icon_data_bytes);
        });
    }

    [[nodiscard]] bool notify_log(log_level level, std::string_view logger,
                                  const nlohmann::json& data) noexcept {
        const request_context synthetic{
            nullptr, {}, std::nullopt, std::nullopt, detail::request_sink_handle::inactive()};
        return emit_log_impl(level, logger, data, synthetic, true);
    }
    [[nodiscard]] bool notify_log(log_level level, const nlohmann::json& data) noexcept {
        return notify_log(level, std::string_view{}, data);
    }
    [[nodiscard]] bool notify_resource_updated(std::string_view uri) noexcept {
        if (!options_.enable_resource_subscriptions || !detail::valid_resource_uri(uri)) return false;
        try {
            std::lock_guard lock(mutex_);
            if (!serving() || protocol_ != connection::ready || !subscriptions_.contains(uri)) return false;
            auto wire = detail::encode_resource_updated_notification(uri);
            return wire.has_value() && emit_notification_locked(*wire);
        } catch (...) { return false; }
    }

    std::expected<void, sdk_error> start() {
        {
            std::lock_guard lock(mutex_);
            if (state_ != lifecycle::configuring) return local_error("Server already started or stopped");
            state_ = lifecycle::starting;
            if (options_.max_icon_data_bytes == 0 || options_.max_binary_content_bytes == 0 ||
                options_.max_resource_subscriptions == 0 ||
                !detail::valid_log_level(options_.default_log_level) ||
                !detail::valid_server_info(info_, options_.max_icon_data_bytes) ||
                !detail::valid_optional_text(options_.instructions) ||
                (options_.list_page_size.has_value() && *options_.list_page_size == 0) ||
                !options_.max_pending_requests || !options_.tool_burst ||
                !std::isfinite(options_.tool_requests_per_second) ||
                options_.tool_requests_per_second <= 0 || !options_.now) {
                state_ = lifecycle::stopped;
                return local_error("Invalid server limits");
            }
            active_log_level_ = options_.default_log_level;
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
            subscriptions_.clear();
            ++subscriptions_version_;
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
            for (auto* scope = active_; scope != nullptr; scope = scope->previous) {
                if (scope->owner == value) return true;
            }
            return false;
        }
    };
    class bound_request_sinks final : public detail::request_sinks {
        server& owner_;
        const std::shared_ptr<operation>& op_;
        const request_context& context_;
    public:
        bound_request_sinks(server& owner, const std::shared_ptr<operation>& op,
                            const request_context& context) noexcept
            : owner_(owner), op_(op), context_(context) {}
        bool can_emit_progress() const noexcept override {
            if (owner_.policy_.in_filter_scope()) return false;
            std::lock_guard lock(owner_.mutex_);
            return !op_->cancelled && owner_.serving() && owner_.protocol_ == connection::ready;
        }
        bool can_emit_log() const noexcept override {
            if (!owner_.options_.enable_logging || owner_.policy_.in_filter_scope()) return false;
            std::lock_guard lock(owner_.mutex_);
            return owner_.serving() && owner_.protocol_ == connection::ready;
        }
        bool emit_progress(const progress_token& token, double value,
                           std::optional<double> total, std::string_view message) const noexcept override {
            return owner_.emit_progress_impl(op_, context_, token, value, total, message);
        }
        bool emit_log(log_level level, std::string_view logger,
                      const nlohmann::json& data) const noexcept override {
            return owner_.emit_log_impl(level, logger, data, context_, false);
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
    std::mutex mutation_mutex_;
    std::mutex mutex_;
    lifecycle state_ = lifecycle::configuring;
    connection protocol_ = connection::await_initialize;
    std::atomic<std::shared_ptr<const detail::registry_snapshot>> snapshot_;
    log_level active_log_level_;
    std::set<std::string, std::less<>> subscriptions_;
    std::uint64_t subscriptions_version_ = 0;
    std::vector<std::shared_ptr<operation>> inflight_;
    std::unique_ptr<detail::owned_executor> executor_;

    static std::expected<void, sdk_error> local_error(const char* message) {
        return std::unexpected(sdk_error{sdk_errc::invalid_state, message});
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
    bool serving() const noexcept { return state_ == lifecycle::starting || state_ == lifecycle::running; }
    bool mutable_state() const noexcept { return state_ != lifecycle::stopping && state_ != lifecycle::stopped; }
    void complete(const std::shared_ptr<operation>& op) noexcept {
        std::lock_guard lock(mutex_); std::erase(inflight_, op);
    }

    // Every RPC response passes the final encoded-frame check while mutex_ is held.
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
        return transport_send_(wire).has_value() && !failed_initialization;
    }
    bool emit_notification_locked(const nlohmann::json& wire) noexcept {
        try {
            const auto limit = transport_frame_limit_();
            if (!detail::server_policy::frame_fits(wire, limit)) return false;
            return transport_send_(wire).has_value();
        } catch (...) { return false; }
    }
    void emit_list_changed_locked(detail::list_changed_category category) noexcept {
        try { (void)emit_notification_locked(detail::encode_list_changed_notification(category)); }
        catch (...) {}
    }
    bool emit_if_active(const std::shared_ptr<operation>& op, response reply, std::string_view method) {
        std::lock_guard lock(mutex_);
        if (op->cancelled || !serving()) return true;
        return emit(std::move(reply), method);
    }

    bool emit_progress_impl(const std::shared_ptr<operation>& op, const request_context& ctx,
                            const progress_token& token, double value,
                            std::optional<double> total, std::string_view message) noexcept {
        if (policy_.in_filter_scope()) return false;
        try {
            {
                std::lock_guard lock(mutex_);
                if (op->cancelled || !serving() || protocol_ != connection::ready) return false;
            }
            auto wire = detail::encode_progress_notification(token, value, total, message, policy_, ctx);
            if (!wire) return false;
            std::lock_guard lock(mutex_);
            if (op->cancelled || !serving() || protocol_ != connection::ready) return false;
            return emit_notification_locked(*wire);
        } catch (...) { return false; }
    }
    bool emit_log_impl(log_level level, std::string_view logger, const nlohmann::json& data,
                       const request_context& ctx, bool enter_callback_scope) noexcept {
        if (!options_.enable_logging || policy_.in_filter_scope() || !detail::valid_log_level(level))
            return false;
        try {
            {
                std::lock_guard lock(mutex_);
                if (!serving() || protocol_ != connection::ready ||
                    !detail::log_level_enabled(level, active_log_level_))
                    return false;
            }
            std::optional<nlohmann::json> wire;
            if (enter_callback_scope) {
                callback_scope scope(this);
                wire = detail::encode_log_notification(level, logger, data, policy_, ctx);
            } else {
                wire = detail::encode_log_notification(level, logger, data, policy_, ctx);
            }
            if (!wire) return false;
            std::lock_guard lock(mutex_);
            if (!serving() || protocol_ != connection::ready ||
                !detail::log_level_enabled(level, active_log_level_))
                return false;
            return emit_notification_locked(*wire);
        } catch (...) { return false; }
    }

    template<class Apply>
    std::expected<void, sdk_error> commit_mutation(Apply&& apply_fn) {
        std::shared_ptr<const detail::registry_snapshot> old_snap;
        {
            std::lock_guard mut_lock(mutation_mutex_);
            {
                std::lock_guard lock(mutex_);
                if (!mutable_state()) return local_error("Server is stopping or stopped");
            }
            auto current = snapshot_.load(std::memory_order_acquire);
            auto staged = std::make_shared<detail::registry_snapshot>(*current);
            detail::registry_delta delta{};
            if (auto res = apply_fn(*staged, delta); !res) return res;

            std::uint64_t sub_ver = 0;
            std::map<std::string, bool> evaluated;
            std::vector<std::string> pending_check;
            std::vector<std::string> dead_uris;
            if (delta.resources_removed) {
                std::lock_guard lock(mutex_);
                if (!mutable_state()) return local_error("Server is stopping or stopped");
                sub_ver = subscriptions_version_;
                pending_check.assign(subscriptions_.begin(), subscriptions_.end());
            }
            for (;;) {
                if (delta.resources_removed) {
                    for (const auto& uri : pending_check) {
                        if (!evaluated.contains(uri)) {
                            const bool alive = staged->matches_resource_uri(uri);
                            evaluated.emplace(uri, alive);
                            if (!alive) dead_uris.push_back(uri);
                        }
                    }
                    pending_check.clear();
                }
                std::lock_guard lock(mutex_);
                if (!mutable_state()) return local_error("Server is stopping or stopped");
                if (delta.resources_removed && subscriptions_version_ != sub_ver) {
                    sub_ver = subscriptions_version_;
                    for (const auto& uri : subscriptions_) {
                        if (!evaluated.contains(uri)) pending_check.push_back(uri);
                    }
                    if (!pending_check.empty()) continue;
                }
                if (serving()) {
                    if (delta.tools_changed) ++staged->tools_generation;
                    if (delta.resources_changed) ++staged->resources_generation;
                    if (delta.resource_templates_changed) ++staged->resource_templates_generation;
                    if (delta.prompts_changed) ++staged->prompts_generation;
                }
                old_snap = snapshot_.exchange(std::move(staged), std::memory_order_acq_rel);
                for (const auto& uri : dead_uris) subscriptions_.erase(uri);
                if (serving() && protocol_ == connection::ready) {
                    if (delta.tools_changed && options_.enable_tools_list_changed)
                        emit_list_changed_locked(detail::list_changed_category::tools);
                    if (delta.any_resource_surface_changed() && options_.enable_resources_list_changed)
                        emit_list_changed_locked(detail::list_changed_category::resources);
                    if (delta.prompts_changed && options_.enable_prompts_list_changed)
                        emit_list_changed_locked(detail::list_changed_category::prompts);
                }
                break;
            }
        }
        return {};
    }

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
                response reply; reply.id = req->id; reply.result = nlohmann::json::object();
                close = !emit(std::move(reply), req->method);
            } else if (req->method == "initialize") {
                close = !emit(initialize(*req), req->method);
            } else if (protocol_ != connection::ready) {
                close = !emit(failure(req->id, error_code::invalid_request, "Server is not initialized"));
            } else if (auto parsed = detail::parse_progress_token(req->params);
                       parsed.status == detail::progress_token_status::invalid) {
                close = !emit(failure(req->id, error_code::invalid_params, "Invalid progress token"), req->method);
            } else if (req->method == "logging/setLevel") {
                close = !emit(handle_logging_set_level_locked(*req), req->method);
            } else {
                progress = std::move(parsed.token);
                op = std::make_shared<operation>(req->id);
                inflight_.push_back(op);
            }
        }
        if (close) { stop(); return; }
        if (!op) return;
        auto done = std::make_shared<completion>(this, op);
        auto queued = executor_->enqueue(req->id, std::move(progress),
            [this, req = *req, op, done](const request_context& context) {
                callback_scope scope(this);
                { std::lock_guard lock(mutex_); if (op->cancelled || !serving()) return; }
                if (req.method == "resources/subscribe" || req.method == "resources/unsubscribe") {
                    bool ok = true;
                    try {
                        ok = req.method == "resources/subscribe"
                            ? handle_resources_subscribe_atomic(req, op)
                            : handle_resources_unsubscribe_atomic(req, op);
                    } catch (...) {
                        ok = emit_if_active(op, failure(req.id, error_code::internal_error, "Internal error"), req.method);
                    }
                    if (!ok) stop();
                    return;
                }
                bound_request_sinks sinks(*this, op, context);
                request_context bound = context;
                bound.sinks = detail::request_sink_handle(&sinks);
                auto snap = snapshot_.load(std::memory_order_acquire);
                auto reply = [&] {
                    try { return detail::dispatch_snapshot_request(req, bound, *snap, policy_, options_); }
                    catch (...) { return failure(req.id, error_code::internal_error, "Internal error"); }
                }();
                bool ok = true;
                {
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
    response handle_logging_set_level_locked(const request& req) {
        if (!options_.enable_logging)
            return failure(req.id, error_code::method_not_found, "Method not found");
        auto level = detail::parse_set_level_params(req.params);
        if (!level) return failure(req.id, error_code::invalid_params, "Invalid logging level");
        active_log_level_ = *level;
        response reply; reply.id = req.id; reply.result = nlohmann::json::object();
        return reply;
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
        const auto snap = snapshot_.load(std::memory_order_acquire);
        response reply; reply.id = req.id;
        reply.result = nlohmann::json{
            {"protocolVersion", "2025-11-25"},
            {"capabilities", detail::build_server_capabilities(*snap, options_)},
            {"serverInfo", nlohmann::json(info_)}
        };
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
    bool handle_resources_subscribe_atomic(const request& req, const std::shared_ptr<operation>& op) {
        if (!options_.enable_resource_subscriptions)
            return emit_if_active(op, failure(req.id, error_code::method_not_found, "Method not found"), req.method);
        auto uri = detail::parse_resource_subscription_params(req.params);
        if (!uri)
            return emit_if_active(op, failure(req.id, error_code::invalid_params, "Invalid resource parameters"), req.method);
        auto checked_snap = snapshot_.load(std::memory_order_acquire);
        if (!checked_snap->matches_resource_uri(*uri))
            return emit_if_active(op, failure(req.id, -32002, "Resource not found"), req.method);
        std::set<std::string, std::less<>> staged_holder;
        staged_holder.emplace(*uri);
        auto node = staged_holder.extract(staged_holder.begin());
        for (;;) {
            std::shared_ptr<const detail::registry_snapshot> cur;
            {
                std::lock_guard lock(mutex_);
                if (op->cancelled || !serving()) return true;
                cur = snapshot_.load(std::memory_order_acquire);
                if (cur == checked_snap) {
                    if (subscriptions_.contains(*uri)) {
                        response reply; reply.id = req.id; reply.result = nlohmann::json::object();
                        return emit(std::move(reply), req.method);
                    }
                    if (subscriptions_.size() >= options_.max_resource_subscriptions) {
                        auto limited = failure(req.id, -32053, "Subscription limit reached");
                        limited.err->data = nlohmann::json{{"reason", "subscription_limit"}};
                        return emit(std::move(limited), req.method);
                    }
                    response reply; reply.id = req.id; reply.result = nlohmann::json::object();
                    if (!emit(std::move(reply), req.method)) return false;
                    subscriptions_.insert(std::move(node));
                    ++subscriptions_version_;
                    return true;
                }
            }
            if (!cur->matches_resource_uri(*uri))
                return emit_if_active(op, failure(req.id, -32002, "Resource not found"), req.method);
            checked_snap = std::move(cur);
        }
    }
    bool handle_resources_unsubscribe_atomic(const request& req, const std::shared_ptr<operation>& op) {
        if (!options_.enable_resource_subscriptions)
            return emit_if_active(op, failure(req.id, error_code::method_not_found, "Method not found"), req.method);
        auto uri = detail::parse_resource_subscription_params(req.params);
        if (!uri)
            return emit_if_active(op, failure(req.id, error_code::invalid_params, "Invalid resource parameters"), req.method);
        std::lock_guard lock(mutex_);
        if (op->cancelled || !serving()) return true;
        response reply; reply.id = req.id; reply.result = nlohmann::json::object();
        if (!emit(std::move(reply), req.method)) return false;
        if (const auto it = subscriptions_.find(*uri); it != subscriptions_.end()) subscriptions_.erase(it);
        return true;
    }
};
} // namespace synapse

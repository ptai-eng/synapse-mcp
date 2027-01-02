#pragma once

#include <synapse/detail/content_codec.hpp>
#include <synapse/detail/deadline_scheduler.hpp>
#include <synapse/detail/frame_sink.hpp>
#include <synapse/detail/message_decoder.hpp>
#include <synapse/detail/notifications.hpp>
#include <synapse/detail/owned_executor.hpp>
#include <synapse/detail/registry.hpp>
#include <synapse/detail/server_events.hpp>
#include <synapse/detail/server_policy.hpp>
#include <synapse/detail/server_subscriptions.hpp>
#include <synapse/detail/uri.hpp>
#include <synapse/executor.hpp>
#include <synapse/observer.hpp>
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
#include <unordered_map>
#include <utility>
#include <vector>

namespace synapse {

#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
namespace detail { struct deadline_test_access; }
#endif

namespace detail { using server_info = ::synapse::server_info; }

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
          transport_send_encoded_([&transport]() -> std::function<std::expected<void, sdk_error>(std::string&&)> {
              if constexpr (requires(std::string&& s) { transport.send_encoded(std::move(s)); }) {
                  return [&transport](std::string&& frame) { return transport.send_encoded(std::move(frame)); };
              } else {
                  return nullptr;
              }
          }()),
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

    std::expected<void, sdk_error> register_tool(tool d, tool_handler h) {
        return register_tool(std::move(d), std::move(h), schema_catalog{}, tool_policy{});
    }
    std::expected<void, sdk_error> register_tool(tool d, tool_handler h, const schema_catalog& c) {
        return register_tool(std::move(d), std::move(h), c, tool_policy{});
    }
    std::expected<void, sdk_error> register_tool(tool d, tool_handler h, tool_policy p) {
        return register_tool(std::move(d), std::move(h), schema_catalog{}, p);
    }
    std::expected<void, sdk_error> register_tool(tool d, tool_handler h, const schema_catalog& c, tool_policy p) {
        return commit_mutation([&](auto& s, auto& del) {
            return detail::apply_tool_upsert(s, del, std::move(d), std::move(h), c, false, options_.max_icon_data_bytes, p);
        });
    }
    std::expected<void, sdk_error> replace_tool(tool d, tool_handler h) {
        return replace_tool(std::move(d), std::move(h), schema_catalog{}, tool_policy{});
    }
    std::expected<void, sdk_error> replace_tool(tool d, tool_handler h, const schema_catalog& c) {
        return replace_tool(std::move(d), std::move(h), c, tool_policy{});
    }
    std::expected<void, sdk_error> replace_tool(tool d, tool_handler h, tool_policy p) {
        return replace_tool(std::move(d), std::move(h), schema_catalog{}, p);
    }
    std::expected<void, sdk_error> replace_tool(tool d, tool_handler h, const schema_catalog& c, tool_policy p) {
        return commit_mutation([&](auto& s, auto& del) {
            return detail::apply_tool_upsert(s, del, std::move(d), std::move(h), c, true, options_.max_icon_data_bytes, p);
        });
    }
    std::expected<void, sdk_error> unregister_tool(std::string_view name) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_tool_unregister(s, del, name); });
    }
    std::expected<void, sdk_error> register_resource(resource d, resource_handler h) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_resource_upsert(s, del, std::move(d), std::move(h), false, options_.max_icon_data_bytes); });
    }
    std::expected<void, sdk_error> replace_resource(resource d, resource_handler h) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_resource_upsert(s, del, std::move(d), std::move(h), true, options_.max_icon_data_bytes); });
    }
    std::expected<void, sdk_error> unregister_resource(std::string_view uri) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_resource_unregister(s, del, uri); });
    }
    std::expected<void, sdk_error> register_resource_template(resource_template d, resource_template_handler h) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_resource_template_upsert(s, del, std::move(d), std::move(h), false, options_.max_icon_data_bytes); });
    }
    std::expected<void, sdk_error> replace_resource_template(resource_template d, resource_template_handler h) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_resource_template_upsert(s, del, std::move(d), std::move(h), true, options_.max_icon_data_bytes); });
    }
    std::expected<void, sdk_error> unregister_resource_template(std::string_view t) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_resource_template_unregister(s, del, t); });
    }
    std::expected<void, sdk_error> register_prompt(prompt d, prompt_handler h) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_prompt_upsert(s, del, std::move(d), std::move(h), false, options_.max_icon_data_bytes); });
    }
    std::expected<void, sdk_error> replace_prompt(prompt d, prompt_handler h) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_prompt_upsert(s, del, std::move(d), std::move(h), true, options_.max_icon_data_bytes); });
    }
    std::expected<void, sdk_error> unregister_prompt(std::string_view name) {
        return commit_mutation([&](auto& s, auto& del) { return detail::apply_prompt_unregister(s, del, name); });
    }
    std::expected<void, sdk_error> register_prompt_completion(std::string p, completion_handler h) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_prompt_completion_upsert(s, std::move(p), std::move(h), false); });
    }
    std::expected<void, sdk_error> replace_prompt_completion(std::string p, completion_handler h) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_prompt_completion_upsert(s, std::move(p), std::move(h), true); });
    }
    std::expected<void, sdk_error> unregister_prompt_completion(std::string_view p) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_prompt_completion_unregister(s, p); });
    }
    std::expected<void, sdk_error> register_resource_template_completion(std::string t, completion_handler h) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_template_completion_upsert(s, std::move(t), std::move(h), false); });
    }
    std::expected<void, sdk_error> replace_resource_template_completion(std::string t, completion_handler h) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_template_completion_upsert(s, std::move(t), std::move(h), true); });
    }
    std::expected<void, sdk_error> unregister_resource_template_completion(std::string_view t) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_template_completion_unregister(s, t); });
    }
    std::expected<void, sdk_error> register_completion(completion_handler h) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_fallback_completion_upsert(s, std::move(h), false); });
    }
    std::expected<void, sdk_error> replace_completion(completion_handler h) {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_fallback_completion_upsert(s, std::move(h), true); });
    }
    std::expected<void, sdk_error> unregister_completion() {
        return commit_mutation([&](auto& s, auto&) { return detail::apply_fallback_completion_unregister(s); });
    }
    std::expected<void, sdk_error> update_registry(registry_batch batch) {
        if (batch.empty()) {
            std::lock_guard lock(mutex_);
            return mutable_state() ? std::expected<void, sdk_error>{} : local_error("Server is stopping or stopped");
        }
        return commit_mutation([&](auto& s, auto& del) {
            return detail::apply_registry_ops(s, del, std::move(batch.ops_), options_.max_icon_data_bytes);
        });
    }

    [[nodiscard]] bool notify_log(log_level level, std::string_view logger, const nlohmann::json& data) noexcept {
        const request_context synthetic{nullptr, {}, std::nullopt, std::nullopt, detail::request_sink_handle::inactive()};
        return emit_log_impl(level, logger, data, synthetic, true);
    }
    [[nodiscard]] bool notify_log(log_level level, const nlohmann::json& data) noexcept {
        return notify_log(level, std::string_view{}, data);
    }
    [[nodiscard]] bool notify_resource_updated(std::string_view uri) noexcept {
        if (!options_.enable_resource_subscriptions || !detail::valid_resource_uri(uri)) return false;
        detail::observer_event_batch batch(options_.observer);
        bool delivered = false;
        try {
            std::lock_guard lock(mutex_);
            if (!serving() || protocol_ != connection::ready || !subscriptions_.contains(uri)) return false;
            auto wire = detail::encode_resource_updated_notification(uri);
            delivered = wire.has_value() && emit_notification_locked(*wire, "notifications/resources/updated", &batch);
        } catch (...) { return false; }
        batch.flush(this);
        return delivered;
    }

    std::expected<void, sdk_error> start() {
        {
            std::lock_guard lock(mutex_);
            if (state_ != lifecycle::configuring) return local_error("Server already started or stopped");
            state_ = lifecycle::starting;
            if (!valid_limits()) { state_ = lifecycle::stopped; return local_error("Invalid server limits"); }
            active_log_level_ = options_.default_log_level;
        }
        try {
            std::shared_ptr<executor> chosen = options_.executor
                ? options_.executor
                : std::shared_ptr<executor>(new detail::owned_executor_adapter(options_.max_pending_requests));
            auto deadlines = std::make_unique<detail::deadline_scheduler>(
                options_.now, [this](const std::shared_ptr<detail::deadline_entry>& entry) {
                    callback_scope scope(this);
                    entry->stop.request_stop();
                });
            if ([&] { std::lock_guard lock(mutex_); executor_ = chosen; deadline_scheduler_ = std::move(deadlines); return state_ != lifecycle::starting; }()) {
                stop(); (void)wait(); return local_error("Server stopped during startup");
            }
            if (auto started_exec = chosen->bind_and_start(); !started_exec) { stop(); (void)wait(); return started_exec; }
            auto result = transport_start_(
                [this](const auto& wire) { callback_scope scope(this); try { receive(wire); } catch (...) { stop(); } },
                [this](close_reason reason) { callback_scope scope(this); stop_with_reason(reason); });
            if (!result) { stop(); (void)wait(); return result; }
            if ([&] { std::lock_guard lock(mutex_); const bool ch = state_ != lifecycle::starting; if (!ch) state_ = lifecycle::running; return ch; }()) {
                stop(); (void)wait(); return local_error("Server stopped during startup");
            }
            return {};
        } catch (...) {
            stop(); (void)wait();
            return std::unexpected(sdk_error{sdk_errc::resource_exhausted, "Cannot start server work"});
        }
    }

    void stop() noexcept { stop_with_reason(close_reason::requested_stop); }

    std::expected<void, sdk_error> wait() {
        if (callback_scope::contains(this)) return local_error("Cannot wait inside SDK callback");
        if (auto result = transport_wait_(); !result) return result;
        std::shared_ptr<executor> exec;
        detail::deadline_scheduler* deadlines = nullptr;
        { std::lock_guard lock(mutex_); exec = executor_; deadlines = deadline_scheduler_.get(); }
        if (exec) if (auto result = exec->wait(); !result) return result;
        if (deadlines) if (auto result = deadlines->wait(); !result) return result;
        { std::lock_guard lock(mutex_); state_ = lifecycle::stopped; }
        return {};
    }

    std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) {
        if (callback_scope::contains(this)) return std::unexpected(local_error("Cannot wait inside SDK callback").error());
        const auto deadline = std::chrono::steady_clock::now() + (std::max)(timeout, std::chrono::milliseconds::zero());
        auto transport = transport_wait_for_(timeout);
        if (!transport || !*transport) return transport;
        std::shared_ptr<executor> exec;
        detail::deadline_scheduler* deadlines = nullptr;
        { std::lock_guard lock(mutex_); exec = executor_; deadlines = deadline_scheduler_.get(); }
        auto rem = [&] { return (std::max)(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()), std::chrono::milliseconds::zero()); };
        if (exec) { auto r = exec->wait_for(rem()); if (!r || !*r) return r; }
        if (deadlines) { auto r = deadlines->wait_for(rem()); if (!r || !*r) return r; }
        { std::lock_guard lock(mutex_); state_ = lifecycle::stopped; }
        return true;
    }

private:
#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
    friend struct detail::deadline_test_access;
#endif
    enum class lifecycle { configuring, starting, running, stopping, stopped };
    enum class connection { await_initialize, await_initialized, ready, closing };
    using operation = detail::server_operation;
    using callback_scope = detail::server_callback_scope;
    using inflight_map = std::unordered_map<
        detail::request_id_key, std::shared_ptr<operation>,
        detail::request_id_key_hash, detail::request_id_key_equal>;

    struct completion {
        server* owner; std::shared_ptr<operation> op;
        ~completion() { detail::deadline_scheduler::disarm(op->deadline); owner->complete(op); }
    };
    class bound_request_sinks final : public detail::request_sinks {
        server& owner_;
        const std::shared_ptr<operation>& op_;
        const request_context& context_;
    public:
        bound_request_sinks(server& owner, const std::shared_ptr<operation>& op, const request_context& ctx) noexcept
            : owner_(owner), op_(op), context_(ctx) {}
        bool can_emit_progress() const noexcept override {
            if (owner_.policy_.in_filter_scope()) return false;
            if (op_->deadline && op_->deadline->timed_out.load(std::memory_order_acquire)) return false;
            std::lock_guard lock(owner_.mutex_);
            return !op_->cancelled && owner_.serving() && owner_.protocol_ == connection::ready;
        }
        bool can_emit_log() const noexcept override {
            if (!owner_.options_.enable_logging || owner_.policy_.in_filter_scope()) return false;
            std::lock_guard lock(owner_.mutex_);
            return owner_.serving() && owner_.protocol_ == connection::ready;
        }
        bool emit_progress(const progress_token& token, double value, std::optional<double> total, std::string_view message) const noexcept override {
            return owner_.emit_progress_impl(op_, context_, token, value, total, message);
        }
        bool emit_log(log_level level, std::string_view logger, const nlohmann::json& data) const noexcept override {
            return owner_.emit_log_impl(level, logger, data, context_, false);
        }
    };

    server_info info_;
    server_options options_;
    detail::server_policy policy_{options_};
    std::function<std::expected<void, sdk_error>(stdio_transport::message_callback, stdio_transport::close_callback)> transport_start_;
    std::function<std::expected<void, sdk_error>(const nlohmann::json&)> transport_send_;
    std::function<std::expected<void, sdk_error>(std::string&&)> transport_send_encoded_;
    std::function<void()> transport_stop_;
    std::function<std::expected<void, sdk_error>()> transport_wait_;
    std::function<std::expected<bool, sdk_error>(std::chrono::milliseconds)> transport_wait_for_;
    std::function<std::size_t()> transport_frame_limit_;
    std::mutex mutation_mutex_;
    std::mutex mutex_;
    lifecycle state_ = lifecycle::configuring;
    connection protocol_ = connection::await_initialize;
    std::atomic<std::shared_ptr<const detail::registry_snapshot>> snapshot_;
    std::atomic<bool> closed_emitted_{false};
    log_level active_log_level_;
    std::set<std::string, std::less<>> subscriptions_;
    std::uint64_t subscriptions_version_ = 0;
    inflight_map inflight_;
    std::shared_ptr<executor> executor_;
    std::unique_ptr<detail::deadline_scheduler> deadline_scheduler_;

    bool valid_limits() const {
        return options_.max_icon_data_bytes != 0 && options_.max_binary_content_bytes != 0 &&
               options_.max_resource_subscriptions != 0 &&
               detail::valid_log_level(options_.default_log_level) &&
               detail::valid_server_info(info_, options_.max_icon_data_bytes) &&
               detail::valid_optional_text(options_.instructions) &&
               (!options_.list_page_size.has_value() || *options_.list_page_size != 0) &&
               (!options_.default_tool_deadline.has_value() || *options_.default_tool_deadline > std::chrono::milliseconds::zero()) &&
               options_.max_pending_requests != 0 && options_.tool_burst != 0 &&
               std::isfinite(options_.tool_requests_per_second) && options_.tool_requests_per_second > 0 &&
               static_cast<bool>(options_.now);
    }
    static std::expected<void, sdk_error> local_error(const char* m) { return std::unexpected(sdk_error{sdk_errc::invalid_state, m}); }
    static response failure(json_rpc_id id, int code, const char* m) { response r; r.id = std::move(id); r.err = error{code, m}; return r; }
    static response failure(json_rpc_id id, error_code code, const char* m) { return failure(std::move(id), static_cast<int>(code), m); }
    static response deadline_failure(json_rpc_id id) {
        auto r = failure(std::move(id), -32055, "Deadline exceeded");
        r.err->data = nlohmann::json{{"reason", "deadline_exceeded"}};
        return r;
    }
    static response tool_failure(json_rpc_id id) {
        response r; r.id = std::move(id);
        r.result = nlohmann::json{{"content", nlohmann::json::array({{{"type", "text"}, {"text", "Tool output rejected"}}})}, {"isError", true}};
        return r;
    }
    bool serving() const noexcept { return state_ == lifecycle::starting || state_ == lifecycle::running; }
    bool mutable_state() const noexcept { return state_ != lifecycle::stopping && state_ != lifecycle::stopped; }

    void stop_with_reason(close_reason reason) noexcept {
        std::shared_ptr<executor> exec;
        detail::deadline_scheduler* deadlines = nullptr;
        detail::observer_event_batch batch(options_.observer);
        {
            std::lock_guard lock(mutex_);
            if (state_ == lifecycle::stopped) return;
            state_ = lifecycle::stopping; protocol_ = connection::closing;
            subscriptions_.clear(); ++subscriptions_version_;
            for (auto& [k, op] : inflight_) { (void)k; op->cancelled = true; }
            exec = executor_; deadlines = deadline_scheduler_.get();
            if (!closed_emitted_.exchange(true, std::memory_order_acq_rel)) batch.record_session_closed(reason);
        }
        if (exec) { callback_scope scope(this); exec->stop(); }
        if (deadlines) deadlines->stop();
        transport_stop_();
        batch.flush(this);
    }

    void complete(const std::shared_ptr<operation>& op) noexcept {
        const auto view = detail::request_id_key_view::from(op->id);
        if (!view) return;
        std::lock_guard lock(mutex_);
        if (const auto it = inflight_.find(*view); it != inflight_.end() && it->second == op) inflight_.erase(it);
    }

    bool emit(response reply, std::string_view method = {}) {
        const auto limit = transport_frame_limit_();
        if (transport_send_encoded_) {
            auto frame = detail::frame_sink::encode(reply, limit);
            bool failed_init = false;
            if (!frame) {
                failed_init = method == "initialize" && reply.result.has_value();
                reply = (method == "tools/call" && reply.result)
                    ? tool_failure(reply.id) : failure(reply.id, error_code::internal_error, "Internal error");
                frame = detail::frame_sink::encode(reply, limit);
                if (!frame) return false;
            }
            return transport_send_encoded_(std::move(*frame)).has_value() && !failed_init;
        }
        bool failed_init = false;
        if (!detail::frame_sink::encode(reply, limit)) {
            failed_init = method == "initialize" && reply.result.has_value();
            reply = (method == "tools/call" && reply.result)
                ? tool_failure(reply.id) : failure(reply.id, error_code::internal_error, "Internal error");
            if (!detail::frame_sink::encode(reply, limit)) return false;
        }
        return transport_send_(nlohmann::json(reply)).has_value() && !failed_init;
    }
    bool emit_notification_locked(const nlohmann::json& wire, std::string_view method, detail::observer_event_batch* batch) noexcept {
        bool delivered = false;
        try {
            const auto limit = transport_frame_limit_();
            if (auto frame = detail::frame_sink::encode(wire, limit)) {
                delivered = transport_send_encoded_
                    ? transport_send_encoded_(std::move(*frame)).has_value()
                    : transport_send_(wire).has_value();
            }
        } catch (...) { delivered = false; }
        if (batch) batch->record_notification(method, delivered);
        return delivered;
    }
    void emit_list_changed_locked(detail::list_changed_category c, detail::observer_event_batch& batch) noexcept {
        std::string_view m = "notifications/tools/list_changed";
        if (c == detail::list_changed_category::resources) m = "notifications/resources/list_changed";
        else if (c == detail::list_changed_category::prompts) m = "notifications/prompts/list_changed";
        try { (void)emit_notification_locked(detail::encode_list_changed_notification(c), m, &batch); } catch (...) {}
    }
    bool emit_if_active(const std::shared_ptr<operation>& op, response reply, std::string_view method) {
        std::lock_guard lock(mutex_);
        return (op->cancelled || !serving()) ? true : emit(std::move(reply), method);
    }

    bool emit_progress_impl(const std::shared_ptr<operation>& op, const request_context& ctx,
                            const progress_token& token, double value, std::optional<double> total, std::string_view message) noexcept {
        if (policy_.in_filter_scope() || (op->deadline && op->deadline->timed_out.load(std::memory_order_acquire))) return false;
        detail::observer_event_batch batch(options_.observer);
        bool delivered = false;
        try {
            { std::lock_guard lock(mutex_); if (op->cancelled || !serving() || protocol_ != connection::ready) return false; }
            auto wire = detail::encode_progress_notification(token, value, total, message, policy_, ctx);
            if (!wire) return false;
            std::lock_guard lock(mutex_);
            if (op->cancelled || !serving() || protocol_ != connection::ready ||
                (op->deadline && op->deadline->timed_out.load(std::memory_order_acquire))) return false;
            delivered = emit_notification_locked(*wire, "notifications/progress", &batch);
        } catch (...) { return false; }
        batch.flush(this);
        return delivered;
    }
    bool emit_log_impl(log_level level, std::string_view logger, const nlohmann::json& data,
                       const request_context& ctx, bool enter_callback_scope) noexcept {
        if (!options_.enable_logging || policy_.in_filter_scope() || !detail::valid_log_level(level)) return false;
        detail::observer_event_batch batch(options_.observer);
        bool delivered = false;
        try {
            { std::lock_guard lock(mutex_); if (!serving() || protocol_ != connection::ready || !detail::log_level_enabled(level, active_log_level_)) return false; }
            std::optional<nlohmann::json> wire;
            if (enter_callback_scope) { callback_scope scope(this); wire = detail::encode_log_notification(level, logger, data, policy_, ctx); }
            else wire = detail::encode_log_notification(level, logger, data, policy_, ctx);
            if (!wire) return false;
            std::lock_guard lock(mutex_);
            if (!serving() || protocol_ != connection::ready || !detail::log_level_enabled(level, active_log_level_)) return false;
            delivered = emit_notification_locked(*wire, "notifications/message", &batch);
        } catch (...) { return false; }
        batch.flush(this);
        return delivered;
    }

    template<class Apply>
    std::expected<void, sdk_error> commit_mutation(Apply&& apply_fn) {
        std::shared_ptr<const detail::registry_snapshot> old_snap;
        detail::observer_event_batch batch(options_.observer);
        {
            std::lock_guard mut_lock(mutation_mutex_);
            { std::lock_guard lock(mutex_); if (!mutable_state()) return local_error("Server is stopping or stopped"); }
            auto staged = std::make_shared<detail::registry_snapshot>(*snapshot_.load(std::memory_order_acquire));
            detail::registry_delta delta{};
            if (auto res = apply_fn(*staged, delta); !res) return res;
            std::uint64_t sub_ver = 0;
            std::map<std::string, bool> evaluated;
            std::vector<std::string> pending_check, dead_uris;
            if (delta.resources_removed) {
                std::lock_guard lock(mutex_);
                if (!mutable_state()) return local_error("Server is stopping or stopped");
                sub_ver = subscriptions_version_;
                pending_check.assign(subscriptions_.begin(), subscriptions_.end());
            }
            for (;;) {
                if (delta.resources_removed) detail::evaluate_dead_subscriptions(*staged, pending_check, evaluated, dead_uris);
                std::lock_guard lock(mutex_);
                if (!mutable_state()) return local_error("Server is stopping or stopped");
                if (delta.resources_removed && subscriptions_version_ != sub_ver) {
                    sub_ver = subscriptions_version_;
                    for (const auto& uri : subscriptions_) if (!evaluated.contains(uri)) pending_check.push_back(uri);
                    if (!pending_check.empty()) continue;
                }
                if (serving()) {
                    if (delta.tools_changed) ++staged->tools_generation;
                    if (delta.resources_changed) ++staged->resources_generation;
                    if (delta.resource_templates_changed) ++staged->resource_templates_generation;
                    if (delta.prompts_changed) ++staged->prompts_generation;
                }
                batch.record_registry_updated(staged->tools_generation, staged->resources_generation, staged->resource_templates_generation, staged->prompts_generation);
                old_snap = snapshot_.exchange(std::move(staged), std::memory_order_acq_rel);
                for (const auto& uri : dead_uris) subscriptions_.erase(uri);
                if (serving() && protocol_ == connection::ready) {
                    if (delta.tools_changed && options_.enable_tools_list_changed) emit_list_changed_locked(detail::list_changed_category::tools, batch);
                    if (delta.any_resource_surface_changed() && options_.enable_resources_list_changed) emit_list_changed_locked(detail::list_changed_category::resources, batch);
                    if (delta.prompts_changed && options_.enable_prompts_list_changed) emit_list_changed_locked(detail::list_changed_category::prompts, batch);
                }
                break;
            }
        }
        batch.flush(this); // Strictly outside BOTH server::mutex_ and mutation_mutex_.
        return {};
    }

    void receive(const nlohmann::json& wire) {
        auto decoded = detail::decode_message(wire);
        if (!decoded) {
            if (wire.is_object() && wire.contains("method") && !wire.contains("id")) return;
            bool ok = true; { std::lock_guard lock(mutex_); if (serving()) ok = emit(decoded.error()); }
            if (!ok) stop();
            return;
        }
        if (auto* note = std::get_if<notification>(&*decoded)) { notify(*note); return; }
        auto* req = std::get_if<request>(&*decoded);
        if (!req) return;
        const auto id_key = detail::request_id_key::from(req->id);
        if (!id_key) return;
        std::shared_ptr<operation> op;
        std::optional<progress_token> progress;
        bool close = false;
        {
            std::lock_guard lock(mutex_);
            if (!serving() || protocol_ == connection::closing) return;
            if (inflight_.contains(id_key->view())) {
                (void)emit(failure(nullptr, error_code::invalid_request, "Duplicate in-flight request ID"));
                protocol_ = connection::closing; close = true;
            } else if (req->method == "ping") {
                response r; r.id = req->id; r.result = nlohmann::json::object(); close = !emit(std::move(r), req->method);
            } else if (req->method == "initialize") { close = !emit(initialize(*req), req->method); }
            else if (protocol_ != connection::ready) { close = !emit(failure(req->id, error_code::invalid_request, "Server is not initialized")); }
            else if (auto p = detail::parse_progress_token(req->params); p.status == detail::progress_token_status::invalid) {
                close = !emit(failure(req->id, error_code::invalid_params, "Invalid progress token"), req->method);
            } else if (req->method == "logging/setLevel") { close = !emit(handle_logging_set_level_locked(*req), req->method); }
            else { progress = std::move(p.token); op = std::make_shared<operation>(req->id); inflight_.emplace(*id_key, op); }
        }
        if (close) { stop(); return; }
        if (!op) return;
        std::string tool_name;
        tool_concurrency lane = tool_concurrency::exclusive;
        std::optional<std::chrono::milliseconds> eff_timeout;
        if (req->method == "tools/call") {
            eff_timeout = options_.default_tool_deadline;
            if (req->params && req->params->is_object() && req->params->contains("name") && (*req->params)["name"].is_string()) {
                tool_name = (*req->params)["name"].get<std::string>();
                const auto hint = snapshot_.load(std::memory_order_acquire);
                if (const auto it = hint->tools.find(tool_name); it != hint->tools.end()) {
                    lane = it->second->policy.concurrency;
                    if (it->second->policy.deadline.has_value()) eff_timeout = it->second->policy.deadline;
                }
            }
        }
        std::optional<std::chrono::steady_clock::time_point> deadline_tp;
        if (options_.observer || eff_timeout.has_value()) {
            op->admitted_at = options_.now(); op->has_admitted_at = true;
            if (eff_timeout.has_value()) {
                deadline_tp = op->admitted_at + *eff_timeout;
                op->deadline = std::make_shared<detail::deadline_entry>();
                (void)deadline_scheduler_->schedule(*deadline_tp, op->deadline);
            }
        }
        auto done = std::make_shared<completion>(this, op);
        auto queued = executor_->enqueue(execution_request{
            req->id, std::move(progress), deadline_tp, lane,
            [this, req = *req, tool_name, lane, op, done](const request_context& ctx) { execute_request(req, tool_name, lane, op, ctx); }});
        if (!queued) {
            detail::deadline_scheduler::disarm(op->deadline);
            if (queued.error().code != sdk_errc::resource_exhausted) return;
            detail::observer_event_batch batch(options_.observer);
            bool ok = true;
            {
                std::lock_guard lock(mutex_);
                if (!op->cancelled && serving()) {
                    auto r = failure(req->id, -32052, "Request queue is full");
                    r.err->data = nlohmann::json{{"reason", "queue_full"}};
                    batch.record_admission_rejected(req->method, tool_name, -32052, "queue_full");
                    ok = emit(std::move(r));
                }
            }
            batch.flush(this);
            if (!ok) stop();
        }
    }

    void execute_request(const request& req, const std::string& tool_name, tool_concurrency lane,
                         const std::shared_ptr<operation>& op, const request_context& ctx) {
        callback_scope scope(this);
        auto snap = snapshot_.load(std::memory_order_acquire);
        if (executor_->supports_concurrent() && req.method == "tools/call" &&
            lane == tool_concurrency::concurrent && !tool_name.empty() &&
            !op->promoted_exclusive.load(std::memory_order_acquire)) {
            if (const auto live = snap->tools.find(tool_name);
                live != snap->tools.end() && live->second->policy.concurrency == tool_concurrency::exclusive) {
                if (!op->promoted_exclusive.exchange(true, std::memory_order_acq_rel)) {
                    (void)executor_->reschedule_exclusive(req.id);
                    return;
                }
            }
        }
        bool timed_out_early = false;
        {
            std::lock_guard lock(mutex_);
            if (op->cancelled || !serving()) return;
            timed_out_early = op->deadline && op->deadline->timed_out.load(std::memory_order_acquire);
        }
        detail::request_observer_guard obs(options_.observer, options_.now, req.method, tool_name, *op);
        if (timed_out_early) {
            bool ok = true, cancelled = false;
            { std::lock_guard lock(mutex_); if (op->cancelled || !serving()) cancelled = true; else ok = emit(deadline_failure(req.id), req.method); }
            detail::deadline_scheduler::disarm(op->deadline);
            obs.finish(cancelled ? 0 : -32055, false, cancelled, !cancelled, cancelled ? std::string_view{} : std::string_view{"deadline_exceeded"});
            if (!ok) stop();
            return;
        }
        if (req.method == "resources/subscribe" || req.method == "resources/unsubscribe") {
            detail::observer_event_batch batch(options_.observer);
            bool ok = true; int err_code = 0;
            try {
                auto sv = [this] { return serving(); };
                auto el = [this](response r, std::string_view m) { return emit(std::move(r), m); };
                auto ea = [this](const auto& o, response r, std::string_view m) { return emit_if_active(o, std::move(r), m); };
                ok = req.method == "resources/subscribe"
                    ? detail::handle_resources_subscribe_atomic_impl(req, op, options_, mutex_, snapshot_, subscriptions_, subscriptions_version_, batch, sv, el, ea)
                    : detail::handle_resources_unsubscribe_atomic_impl(req, op, options_, mutex_, subscriptions_, sv, el, ea);
            } catch (...) { err_code = static_cast<int>(error_code::internal_error); ok = emit_if_active(op, failure(req.id, error_code::internal_error, "Internal error"), req.method); }
            batch.flush(this); detail::deadline_scheduler::disarm(op->deadline); obs.finish(err_code, false, false, false, {});
            if (!ok) stop();
            return;
        }
        std::optional<detail::merged_stop_guard> merged;
        bound_request_sinks sinks(*this, op, ctx);
        request_context bound = ctx;
        if (op->deadline) { merged.emplace(ctx.stop, op->deadline->stop.get_token()); bound.stop = merged->token(); }
        bound.sinks = detail::request_sink_handle(&sinks);
        detail::tool_call_outcome outcome{};
        auto reply = [&] {
            try { return detail::dispatch_snapshot_request(req, bound, *snap, policy_, options_, &outcome); }
            catch (...) { return failure(req.id, error_code::internal_error, "Internal error"); }
        }();
        bool ok = true, was_cancelled = false, was_timed_out = false;
        int err_code = reply.err ? reply.err->code : 0;
        const bool is_tool_err = reply.result && reply.result->is_object() && reply.result->value("isError", false);
        std::string_view reject_reason = outcome.rejected_reason;
        {
            std::lock_guard lock(mutex_);
            if (op->cancelled || !serving()) was_cancelled = true;
            else if (op->deadline && op->deadline->timed_out.load(std::memory_order_acquire)) {
                was_timed_out = true; err_code = -32055; reject_reason = "deadline_exceeded";
                ok = emit(deadline_failure(req.id), req.method);
            } else ok = emit(std::move(reply), req.method);
        }
        detail::deadline_scheduler::disarm(op->deadline);
        obs.finish(was_cancelled ? 0 : err_code, !was_timed_out && is_tool_err, was_cancelled, was_timed_out, was_cancelled ? std::string_view{} : reject_reason);
        if (!ok) stop();
    }

    response handle_logging_set_level_locked(const request& req) {
        if (!options_.enable_logging) return failure(req.id, error_code::method_not_found, "Method not found");
        auto level = detail::parse_set_level_params(req.params);
        if (!level) return failure(req.id, error_code::invalid_params, "Invalid logging level");
        active_log_level_ = *level;
        response r; r.id = req.id; r.result = nlohmann::json::object(); return r;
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
        response r; r.id = req.id;
        r.result = nlohmann::json{{"protocolVersion", "2025-11-25"}, {"capabilities", detail::build_server_capabilities(*snap, options_)}, {"serverInfo", nlohmann::json(info_)}};
        if (options_.instructions.has_value()) (*r.result)["instructions"] = *options_.instructions;
        protocol_ = connection::await_initialized;
        return r;
    }
    void notify(const notification& note) {
        std::shared_ptr<operation> cancelled;
        std::shared_ptr<executor> exec;
        {
            std::lock_guard lock(mutex_);
            if (!serving()) return;
            if (note.method == "notifications/initialized") {
                if (protocol_ == connection::await_initialized && (!note.params || note.params->is_object())) protocol_ = connection::ready;
            } else if (note.method == "notifications/cancelled" && note.params && note.params->is_object() &&
                note.params->contains("requestId") && detail::is_request_id((*note.params)["requestId"]) &&
                (!note.params->contains("reason") || (*note.params)["reason"].is_string())) {
                const auto id = detail::read_json_rpc_id((*note.params)["requestId"]);
                if (const auto view = detail::request_id_key_view::from(id)) {
                    if (const auto it = inflight_.find(*view); it != inflight_.end()) {
                        it->second->cancelled = true; cancelled = it->second; exec = executor_;
                    }
                }
            }
        }
        if (cancelled) {
            detail::deadline_scheduler::disarm(cancelled->deadline);
            if (exec) { callback_scope scope(this); exec->cancel(cancelled->id); }
        }
    }
};

#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
namespace detail {
struct deadline_test_access {
    static void wake(server& srv) noexcept {
        deadline_scheduler* s = nullptr;
        { std::lock_guard lock(srv.mutex_); s = srv.deadline_scheduler_.get(); }
        if (s) s->wake_for_test();
    }
};
} // namespace detail
#endif

} // namespace synapse

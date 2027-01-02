#pragma once

#include <synapse/detail/notifications.hpp>
#include <synapse/detail/registry.hpp>
#include <synapse/detail/server_events.hpp>
#include <synapse/server_options.hpp>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace synapse::detail {

// Extracted subscription handlers and off-lock pruning helpers (keeps server.hpp < 800 lines).
template<class ServingFn, class EmitLockedFn, class EmitIfActiveFn>
[[nodiscard]] inline bool handle_resources_subscribe_atomic_impl(
    const request& req,
    const std::shared_ptr<server_operation>& op,
    const server_options& options,
    std::mutex& mutex,
    std::atomic<std::shared_ptr<const registry_snapshot>>& snapshot,
    std::set<std::string, std::less<>>& subscriptions,
    std::uint64_t& subscriptions_version,
    observer_event_batch& batch,
    ServingFn&& serving,
    EmitLockedFn&& emit_locked,
    EmitIfActiveFn&& emit_if_active) {
    if (!options.enable_resource_subscriptions) {
        return emit_if_active(op, registry_internal::rpc_failure(
            req.id, error_code::method_not_found, "Method not found"), req.method);
    }
    auto uri = parse_resource_subscription_params(req.params);
    if (!uri) {
        return emit_if_active(op, registry_internal::rpc_failure(
            req.id, error_code::invalid_params, "Invalid resource parameters"), req.method);
    }
    auto checked_snap = snapshot.load(std::memory_order_acquire);
    if (!checked_snap->matches_resource_uri(*uri)) {
        return emit_if_active(op, registry_internal::rpc_failure(
            req.id, -32002, "Resource not found"), req.method);
    }
    std::set<std::string, std::less<>> staged_holder;
    staged_holder.emplace(*uri);
    auto node = staged_holder.extract(staged_holder.begin());
    for (;;) {
        std::shared_ptr<const registry_snapshot> cur;
        {
            std::lock_guard lock(mutex);
            if (op->cancelled || !serving()) return true;
            cur = snapshot.load(std::memory_order_acquire);
            if (cur == checked_snap) {
                if (subscriptions.contains(*uri)) {
                    response reply; reply.id = req.id; reply.result = nlohmann::json::object();
                    return emit_locked(std::move(reply), req.method);
                }
                if (subscriptions.size() >= options.max_resource_subscriptions) {
                    auto limited = registry_internal::rpc_failure(
                        req.id, -32053, "Subscription limit reached");
                    limited.err->data = nlohmann::json{{"reason", "subscription_limit"}};
                    batch.record_admission_rejected(req.method, {}, -32053, "subscription_limit");
                    return emit_locked(std::move(limited), req.method);
                }
                response reply; reply.id = req.id; reply.result = nlohmann::json::object();
                if (!emit_locked(std::move(reply), req.method)) return false;
                subscriptions.insert(std::move(node));
                ++subscriptions_version;
                return true;
            }
        }
        if (!cur->matches_resource_uri(*uri)) {
            return emit_if_active(op, registry_internal::rpc_failure(
                req.id, -32002, "Resource not found"), req.method);
        }
        checked_snap = std::move(cur);
    }
}

template<class ServingFn, class EmitLockedFn, class EmitIfActiveFn>
[[nodiscard]] inline bool handle_resources_unsubscribe_atomic_impl(
    const request& req,
    const std::shared_ptr<server_operation>& op,
    const server_options& options,
    std::mutex& mutex,
    std::set<std::string, std::less<>>& subscriptions,
    ServingFn&& serving,
    EmitLockedFn&& emit_locked,
    EmitIfActiveFn&& emit_if_active) {
    if (!options.enable_resource_subscriptions) {
        return emit_if_active(op, registry_internal::rpc_failure(
            req.id, error_code::method_not_found, "Method not found"), req.method);
    }
    auto uri = parse_resource_subscription_params(req.params);
    if (!uri) {
        return emit_if_active(op, registry_internal::rpc_failure(
            req.id, error_code::invalid_params, "Invalid resource parameters"), req.method);
    }
    std::lock_guard lock(mutex);
    if (op->cancelled || !serving()) return true;
    response reply; reply.id = req.id; reply.result = nlohmann::json::object();
    if (!emit_locked(std::move(reply), req.method)) return false;
    if (const auto it = subscriptions.find(*uri); it != subscriptions.end()) {
        subscriptions.erase(it);
    }
    return true;
}

inline void evaluate_dead_subscriptions(
    const registry_snapshot& staged,
    std::vector<std::string>& pending_check,
    std::map<std::string, bool>& evaluated,
    std::vector<std::string>& dead_uris) {
    for (const auto& uri : pending_check) {
        if (!evaluated.contains(uri)) {
            const bool alive = staged.matches_resource_uri(uri);
            evaluated.emplace(uri, alive);
            if (!alive) dead_uris.push_back(uri);
        }
    }
    pending_check.clear();
}

} // namespace synapse::detail

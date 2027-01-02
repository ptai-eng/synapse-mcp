#pragma once

#include <synapse/handlers.hpp>
#include <synapse/observer.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace synapse {

class server;

namespace detail {

// Wire identity: strings differ from numbers; signed and unsigned representations
// of the same integer compare equal without narrowing uint64 or negating INT64_MIN.
inline bool same_request_id(const json_rpc_id& left, const json_rpc_id& right) noexcept {
    return std::visit([](const auto& a, const auto& b) noexcept {
        using A = std::decay_t<decltype(a)>;
        using B = std::decay_t<decltype(b)>;
        if constexpr (std::is_integral_v<A> && std::is_integral_v<B>) {
            return std::cmp_equal(a, b);
        } else if constexpr (std::is_same_v<A, std::string> && std::is_same_v<B, std::string>) {
            return a == b;
        } else {
            return false;
        }
    }, left, right);
}

enum class request_id_kind : std::uint8_t { neg_int, uint, string };

struct request_id_key_view {
    request_id_kind kind = request_id_kind::uint;
    std::uint64_t number = 0;
    std::string_view text;

    static std::optional<request_id_key_view> from(const json_rpc_id& id) noexcept {
        if (std::holds_alternative<std::nullptr_t>(id)) return std::nullopt;
        if (const auto* s = std::get_if<std::string>(&id)) {
            return request_id_key_view{request_id_kind::string, 0, *s};
        }
        if (const auto* i = std::get_if<std::int64_t>(&id)) {
            if (*i < 0) {
                return request_id_key_view{request_id_kind::neg_int, static_cast<std::uint64_t>(*i), {}};
            }
            return request_id_key_view{request_id_kind::uint, static_cast<std::uint64_t>(*i), {}};
        }
        return request_id_key_view{request_id_kind::uint, std::get<std::uint64_t>(id), {}};
    }
};

struct request_id_key {
    request_id_kind kind = request_id_kind::uint;
    std::uint64_t number = 0;
    std::string text;

    static std::optional<request_id_key> from(const json_rpc_id& id) {
        auto view = request_id_key_view::from(id);
        if (!view) return std::nullopt;
        return request_id_key{view->kind, view->number, std::string(view->text)};
    }

    [[nodiscard]] request_id_key_view view() const noexcept {
        return request_id_key_view{kind, number, text};
    }

    bool operator==(const request_id_key& other) const noexcept = default;
};

struct request_id_key_hash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(const request_id_key_view& key) const noexcept {
        std::size_t h = std::hash<std::uint8_t>{}(static_cast<std::uint8_t>(key.kind));
        const std::size_t payload = (key.kind == request_id_kind::string)
            ? std::hash<std::string_view>{}(key.text)
            : std::hash<std::uint64_t>{}(key.number);
        h ^= payload + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }

    [[nodiscard]] std::size_t operator()(const request_id_key& key) const noexcept {
        return (*this)(key.view());
    }
};

struct request_id_key_equal {
    using is_transparent = void;

    [[nodiscard]] bool operator()(const request_id_key_view& a,
                                  const request_id_key_view& b) const noexcept {
        return a.kind == b.kind && a.number == b.number && a.text == b.text;
    }
    [[nodiscard]] bool operator()(const request_id_key& a,
                                  const request_id_key_view& b) const noexcept {
        return (*this)(a.view(), b);
    }
    [[nodiscard]] bool operator()(const request_id_key_view& a,
                                  const request_id_key& b) const noexcept {
        return (*this)(a, b.view());
    }
    [[nodiscard]] bool operator()(const request_id_key& a,
                                  const request_id_key& b) const noexcept {
        return (*this)(a.view(), b.view());
    }
};

struct deadline_entry {
    std::stop_source stop;
    std::atomic<bool> timed_out{false};
    std::atomic<bool> disarmed{false};
};

struct server_operation {
    json_rpc_id id;
    bool cancelled = false;
    std::atomic<bool> timed_out{false};
    std::atomic<bool> promoted_exclusive{false};
    std::shared_ptr<deadline_entry> deadline;
    std::chrono::steady_clock::time_point admitted_at{};
    bool has_admitted_at = false;
    bool started_emitted = false;

    explicit server_operation(json_rpc_id request_id) : id(std::move(request_id)) {}
};

// Re-entrant callback ownership stack used to reject self-wait calls.
struct server_callback_scope {
    const server* owner;
    server_callback_scope* previous;

    explicit server_callback_scope(const server* value) noexcept
        : owner(value), previous(active_) {
        active_ = this;
    }
    ~server_callback_scope() { active_ = previous; }
    server_callback_scope(const server_callback_scope&) = delete;
    server_callback_scope& operator=(const server_callback_scope&) = delete;

    [[nodiscard]] static bool contains(const server* value) noexcept {
        for (auto* scope = active_; scope != nullptr; scope = scope->previous) {
            if (scope->owner == value) return true;
        }
        return false;
    }

private:
    inline static thread_local server_callback_scope* active_ = nullptr;
};

// Stack-local off-lock observer batch (4 inline slots, 0 heap alloc in normal paths).
// When observer == nullptr, record() is a single null check with zero allocations.
class observer_event_batch {
    struct owned_admission_event {
        std::string method;
        std::string tool_name;
        int error_code = 0;
        std::string reason;
    };

    using event_record = std::variant<
        notification_event,
        owned_admission_event,
        registry_updated_event,
        session_closed_event>;

    const std::shared_ptr<server_observer>& observer_;
    std::array<event_record, 4> inline_{};
    std::size_t inline_count_ = 0;
    std::vector<event_record> overflow_;

    void push(event_record ev) noexcept {
        try {
            if (inline_count_ < inline_.size()) {
                inline_[inline_count_++] = std::move(ev);
            } else {
                overflow_.push_back(std::move(ev));
            }
        } catch (...) {
            // Observer telemetry never fails protocol paths.
        }
    }

    void dispatch(const event_record& ev) const noexcept {
        try {
            std::visit([&](const auto& item) noexcept {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, notification_event>) {
                    observer_->on_notification(item);
                } else if constexpr (std::is_same_v<T, owned_admission_event>) {
                    observer_->on_admission_rejected(admission_rejected_event{
                        item.method, item.tool_name, item.error_code, item.reason});
                } else if constexpr (std::is_same_v<T, registry_updated_event>) {
                    observer_->on_registry_updated(item);
                } else if constexpr (std::is_same_v<T, session_closed_event>) {
                    observer_->on_session_closed(item);
                }
            }, ev);
        } catch (...) {
            // Contain escaping observer exceptions.
        }
    }

public:
    explicit observer_event_batch(const std::shared_ptr<server_observer>& observer) noexcept
        : observer_(observer) {}

    [[nodiscard]] bool enabled() const noexcept { return static_cast<bool>(observer_); }

    void record_notification(std::string_view method, bool delivered) noexcept {
        if (!observer_) return;
        push(notification_event{method, delivered});
    }

    void record_admission_rejected(std::string_view method, std::string_view tool_name,
                                   int error_code, std::string_view reason) noexcept {
        if (!observer_) return;
        try {
            push(owned_admission_event{
                std::string(method), std::string(tool_name), error_code, std::string(reason)});
        } catch (...) {
        }
    }

    void record_registry_updated(std::uint64_t tools_gen, std::uint64_t resources_gen,
                                 std::uint64_t templates_gen, std::uint64_t prompts_gen) noexcept {
        if (!observer_) return;
        push(registry_updated_event{tools_gen, resources_gen, templates_gen, prompts_gen});
    }

    void record_session_closed(close_reason reason) noexcept {
        if (!observer_) return;
        push(session_closed_event{reason});
    }

    void flush(const server* owner) noexcept {
        if (!observer_ || (inline_count_ == 0 && overflow_.empty())) return;
        server_callback_scope scope(owner);
        for (std::size_t i = 0; i < inline_count_; ++i) dispatch(inline_[i]);
        for (const auto& ev : overflow_) dispatch(ev);
        inline_count_ = 0;
        overflow_.clear();
    }
};

struct merged_stop_guard {
    std::stop_source combined;
    struct forwarder {
        std::stop_source* target;
        void operator()() const noexcept { target->request_stop(); }
    };
    std::optional<std::stop_callback<forwarder>> from_exec;
    std::optional<std::stop_callback<forwarder>> from_deadline;
    merged_stop_guard(std::stop_token exec_tok, std::stop_token dl_tok) {
        from_exec.emplace(exec_tok, forwarder{&combined});
        from_deadline.emplace(dl_tok, forwarder{&combined});
    }
    [[nodiscard]] std::stop_token token() const noexcept { return combined.get_token(); }
};

class request_observer_guard {
    const std::shared_ptr<server_observer>& obs_;
    std::function<std::chrono::steady_clock::time_point()> const* now_fn_;
    std::string_view method_;
    std::string_view tool_name_;
    std::chrono::steady_clock::time_point started_at_{};
    std::chrono::nanoseconds queue_wait_{};
public:
    request_observer_guard(const std::shared_ptr<server_observer>& obs,
                           const std::function<std::chrono::steady_clock::time_point()>& now_fn,
                           std::string_view method, std::string_view tool_name,
                           const server_operation& op) noexcept
        : obs_(obs), now_fn_(obs ? &now_fn : nullptr), method_(method), tool_name_(tool_name) {
        if (!obs_) return;
        try {
            started_at_ = (*now_fn_)();
            if (op.has_admitted_at && started_at_ >= op.admitted_at) {
                queue_wait_ = started_at_ - op.admitted_at;
            }
            obs_->on_request_started(request_started_event{method_, tool_name_, queue_wait_});
        } catch (...) {}
    }
    void finish(int err_code, bool is_tool_err, bool cancelled, bool timed_out,
                std::string_view reject_reason) const noexcept {
        if (!obs_) return;
        if (!reject_reason.empty()) {
            try {
                obs_->on_admission_rejected(admission_rejected_event{
                    method_, tool_name_, err_code, reject_reason});
            } catch (...) {}
        }
        try {
            const auto finished_at = (*now_fn_)();
            const auto dur = (finished_at >= started_at_) ? (finished_at - started_at_) : std::chrono::nanoseconds{};
            obs_->on_request_finished(request_finished_event{
                method_, tool_name_, queue_wait_, dur, err_code, is_tool_err, cancelled, timed_out});
        } catch (...) {}
    }
};

} // namespace detail
} // namespace synapse

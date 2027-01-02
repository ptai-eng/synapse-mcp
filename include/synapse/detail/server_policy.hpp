#pragma once

#include <synapse/detail/utf8.hpp>
#include <synapse/server_options.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <expected>
#include <memory>
#include <mutex>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>

namespace synapse::detail {

struct tool_runtime_state {
    std::size_t active = 0;
    std::size_t configured_burst = 0;
    double configured_rps = 0.0;
    double tokens = 0.0;
    std::chrono::steady_clock::time_point last{};
    bool clock_started = false;
};

enum class admission_status {
    ok,
    concurrency_limit,
    global_rate_limited,
    tool_rate_limited
};

// Serializes allow_tool via allow_mutex_, filter_output via filter_mutex_, and
// concurrency + dual token buckets via policy_mutex_. options_.now() is always
// called outside policy_mutex_ (ADR-008 §2.5, §3).
class server_policy {
    const server_options& options_;
    double tokens_;
    std::chrono::steady_clock::time_point last_{};
    bool clock_started_ = false;
    mutable std::mutex policy_mutex_;
    mutable std::mutex allow_mutex_;
    mutable std::mutex filter_mutex_;

    struct filter_scope {
        const server_policy* owner;
        filter_scope* previous;
        explicit filter_scope(const server_policy* value) noexcept
            : owner(value), previous(active_filter_) {
            active_filter_ = this;
        }
        ~filter_scope() { active_filter_ = previous; }
        filter_scope(const filter_scope&) = delete;
        filter_scope& operator=(const filter_scope&) = delete;
        [[nodiscard]] static bool contains(const server_policy* value) noexcept {
            for (auto* scope = active_filter_; scope != nullptr; scope = scope->previous) {
                if (scope->owner == value) return true;
            }
            return false;
        }
    };
    inline static thread_local filter_scope* active_filter_ = nullptr;

    struct allow_scope {
        const server_policy* owner;
        allow_scope* previous;
        explicit allow_scope(const server_policy* value) noexcept
            : owner(value), previous(active_allow_) {
            active_allow_ = this;
        }
        ~allow_scope() { active_allow_ = previous; }
        allow_scope(const allow_scope&) = delete;
        allow_scope& operator=(const allow_scope&) = delete;
        [[nodiscard]] static bool contains(const server_policy* value) noexcept {
            for (auto* scope = active_allow_; scope != nullptr; scope = scope->previous) {
                if (scope->owner == value) return true;
            }
            return false;
        }
    };
    inline static thread_local allow_scope* active_allow_ = nullptr;

    class counting_buffer : public std::streambuf {
        std::size_t size_ = 0;
        const std::size_t limit_;
    protected:
        std::streamsize xsputn(const char*, std::streamsize count) override {
            if (count <= 0) return 0;
            const auto available = limit_ - size_;
            const auto requested = static_cast<std::size_t>(count);
            const auto accepted = (std::min)(available, requested);
            size_ += accepted;
            return static_cast<std::streamsize>(accepted);
        }
        int_type overflow(int_type ch) override {
            if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
            if (size_ == limit_) return traits_type::eof();
            ++size_;
            return ch;
        }
    public:
        explicit counting_buffer(std::size_t limit) : limit_(limit) {}
    };

    void release_tool_slot(const std::shared_ptr<tool_runtime_state>& state) noexcept {
        if (!state) return;
        std::lock_guard lock(policy_mutex_);
        if (state->active > 0) --state->active;
    }

public:
    class tool_admission_guard {
        server_policy* policy_ = nullptr;
        std::shared_ptr<tool_runtime_state> state_;
        friend class server_policy;
        tool_admission_guard(server_policy* policy, std::shared_ptr<tool_runtime_state> state) noexcept
            : policy_(policy), state_(std::move(state)) {}
    public:
        tool_admission_guard() noexcept = default;
        tool_admission_guard(const tool_admission_guard&) = delete;
        tool_admission_guard& operator=(const tool_admission_guard&) = delete;
        tool_admission_guard(tool_admission_guard&& other) noexcept
            : policy_(std::exchange(other.policy_, nullptr)), state_(std::move(other.state_)) {}
        tool_admission_guard& operator=(tool_admission_guard&& other) noexcept {
            if (this != &other) {
                reset();
                policy_ = std::exchange(other.policy_, nullptr);
                state_ = std::move(other.state_);
            }
            return *this;
        }
        ~tool_admission_guard() { reset(); }
        void reset() noexcept {
            if (policy_ && state_) policy_->release_tool_slot(state_);
            policy_ = nullptr;
            state_.reset();
        }
    };

    explicit server_policy(const server_options& options)
        : options_(options), tokens_(static_cast<double>(options.tool_burst)) {}

    bool allow(std::string_view name, const request_context& context) const {
        if (!options_.allow_tool) return true;
        if (allow_scope::contains(this)) return false;
        request_context safe_context = context;
        safe_context.sinks = request_sink_handle::inactive();
        std::lock_guard lock(allow_mutex_);
        allow_scope scope(this);
        return options_.allow_tool(name, safe_context);
    }

    bool consume() {
        const auto now = options_.now();
        std::lock_guard lock(policy_mutex_);
        if (!clock_started_) { last_ = now; clock_started_ = true; }
        if (now > last_) {
            const auto elapsed = std::chrono::duration<double>(now - last_).count();
            tokens_ = (std::min)(static_cast<double>(options_.tool_burst),
                                 tokens_ + elapsed * options_.tool_requests_per_second);
            last_ = now;
        }
        if (tokens_ < 1.0) return false;
        tokens_ -= 1.0;
        return true;
    }

    std::expected<tool_admission_guard, admission_status> try_admit_tool(
        const tool_policy& policy, const std::shared_ptr<tool_runtime_state>& state) {
        // Call options_.now() strictly outside policy_mutex_ (ADR-008 §3).
        const auto now = options_.now();
        std::lock_guard lock(policy_mutex_);
        if (state && policy.rate_limit.has_value()) {
            const auto& limit = *policy.rate_limit;
            if (state->configured_burst != limit.burst ||
                state->configured_rps != limit.requests_per_second) {
                state->configured_burst = limit.burst;
                state->configured_rps = limit.requests_per_second;
                const double cap = static_cast<double>(limit.burst);
                state->tokens = state->clock_started ? (std::min)(state->tokens, cap) : cap;
                if (!state->clock_started) {
                    state->last = now;
                    state->clock_started = true;
                }
            }
        }
        if (state && policy.max_concurrency.has_value() &&
            state->active >= *policy.max_concurrency) {
            return std::unexpected(admission_status::concurrency_limit);
        }
        if (!clock_started_) { last_ = now; clock_started_ = true; }
        if (now > last_) {
            const auto elapsed = std::chrono::duration<double>(now - last_).count();
            tokens_ = (std::min)(static_cast<double>(options_.tool_burst),
                                 tokens_ + elapsed * options_.tool_requests_per_second);
            last_ = now;
        }
        if (state && policy.rate_limit.has_value()) {
            const auto& limit = *policy.rate_limit;
            if (now > state->last) {
                const auto elapsed = std::chrono::duration<double>(now - state->last).count();
                state->tokens = (std::min)(static_cast<double>(limit.burst),
                                           state->tokens + elapsed * limit.requests_per_second);
                state->last = now;
            }
        }
        if (tokens_ < 1.0) {
            return std::unexpected(admission_status::global_rate_limited);
        }
        if (state && policy.rate_limit.has_value() && state->tokens < 1.0) {
            return std::unexpected(admission_status::tool_rate_limited);
        }
        tokens_ -= 1.0;
        if (state && policy.rate_limit.has_value()) {
            state->tokens -= 1.0;
        }
        if (state) {
            ++state->active;
            return tool_admission_guard(this, state);
        }
        return tool_admission_guard{};
    }

    static bool valid_text(std::string_view text) noexcept {
        return valid_text_utf8(text);
    }

    [[nodiscard]] bool has_output_filter() const noexcept {
        return static_cast<bool>(options_.filter_output);
    }

    [[nodiscard]] bool in_filter_scope() const noexcept {
        return filter_scope::contains(this);
    }

    std::expected<std::string, handler_error> filter(std::string_view operation,
        std::string_view text, const request_context& context) const {
        if (!valid_text(text)) return std::unexpected(handler_error{"Invalid output"});
        std::string result(text);
        if (options_.filter_output) {
            if (in_filter_scope()) return std::unexpected(handler_error{"Invalid output"});
            request_context safe_context = context;
            safe_context.sinks = request_sink_handle::inactive();
            std::lock_guard lock(filter_mutex_);
            filter_scope scope(this);
            auto filtered = options_.filter_output(operation, text, safe_context);
            if (!filtered || !valid_text(*filtered)) return std::unexpected(handler_error{"Invalid output"});
            result = std::move(*filtered);
        }
        return result;
    }

    static bool frame_fits(const nlohmann::json& value, std::size_t limit) {
        try {
            counting_buffer buffer(limit);
            std::ostream output(&buffer);
            output.exceptions(std::ios::badbit | std::ios::failbit);
            output << value;
            return true;
        } catch (const std::exception&) { return false; }
    }
};

} // namespace synapse::detail

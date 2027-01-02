#pragma once

#include <synapse/detail/server_events.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace synapse {

// Application-pumped sequential executor for GUI/game-loop/CAD threads.
// Supports 0 Hz idle waiting via wait_for_work(). stop() never joins;
// wait()/wait_for() return immediately if no task is currently executing.
class manual_executor final : public executor {
public:
    explicit manual_executor(std::size_t max_pending = 64)
        : max_pending_(max_pending), stopping_(max_pending == 0), finished_(max_pending == 0) {}

    manual_executor(const manual_executor&) = delete;
    manual_executor& operator=(const manual_executor&) = delete;
    manual_executor(manual_executor&&) = delete;
    manual_executor& operator=(manual_executor&&) = delete;

    ~manual_executor() override {
        stop();
        (void)wait();
    }

    // Executes at most one queued request on the caller thread.
    bool poll_one() noexcept {
        std::shared_ptr<work> current;
        detail::request_id_key active_key;
        {
            std::lock_guard lock(mutex_);
            if (stopping_ || pending_.empty()) return false;
            auto candidate = pending_.front();
            try {
                active_key = candidate->key;
                active_.emplace(active_key, candidate);
            } catch (...) {
                return false;
            }
            current = std::move(candidate);
            pending_.pop_front();
            if (const auto pit = pending_index_.find(active_key.view()); pit != pending_index_.end()) {
                pending_index_.erase(pit);
            }
            ++active_count_;
        }
        {
            pump_scope scope(this);
            try {
                current->call(current->context);
            } catch (...) {
            }
        }
        bool became_finished = false;
        {
            std::lock_guard lock(mutex_);
            if (const auto ait = active_.find(active_key.view()); ait != active_.end()) {
                active_.erase(ait);
            }
            --active_count_;
            if (stopping_ && active_count_ == 0) {
                finished_ = true;
                became_finished = true;
            }
        }
        current.reset();
        if (became_finished) changed_.notify_all();
        return true;
    }

    // Executes up to max_tasks queued requests sequentially.
    std::size_t drain(std::size_t max_tasks = (std::numeric_limits<std::size_t>::max)()) noexcept {
        std::size_t ran = 0;
        while (ran < max_tasks && poll_one()) ++ran;
        return ran;
    }

    // Sleeps purely on a condition variable (0 Hz idle wakeup) until work arrives or stop().
    bool wait_for_work(std::chrono::milliseconds timeout) noexcept {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, (std::max)(timeout, std::chrono::milliseconds::zero()),
                                 [this] { return stopping_ || !pending_.empty(); }) &&
               !stopping_ && !pending_.empty();
    }

    [[nodiscard]] std::size_t pending_count() const noexcept override {
        std::lock_guard lock(mutex_);
        return pending_.size();
    }

private:
    struct work {
        detail::request_id_key key;
        std::stop_source stop;
        request_context context;
        std::function<void(const request_context&)> call;

        work(detail::request_id_key k, execution_request req)
            : key(std::move(k)),
              context{std::move(req.id), stop.get_token(), std::move(req.progress),
                      req.deadline, detail::request_sink_handle::inactive()},
              call(std::move(req.call)) {}
    };

    struct pump_scope {
        const manual_executor* owner;
        pump_scope* previous;
        explicit pump_scope(const manual_executor* value) noexcept
            : owner(value), previous(active_pump_) {
            active_pump_ = this;
        }
        ~pump_scope() { active_pump_ = previous; }
        pump_scope(const pump_scope&) = delete;
        pump_scope& operator=(const pump_scope&) = delete;
        static bool contains(const manual_executor* value) noexcept {
            for (auto* scope = active_pump_; scope != nullptr; scope = scope->previous) {
                if (scope->owner == value) return true;
            }
            return false;
        }
    private:
        inline static thread_local pump_scope* active_pump_ = nullptr;
    };

    using index_map = std::unordered_map<
        detail::request_id_key,
        std::list<std::shared_ptr<work>>::iterator,
        detail::request_id_key_hash,
        detail::request_id_key_equal>;
    using active_map = std::unordered_map<
        detail::request_id_key,
        std::shared_ptr<work>,
        detail::request_id_key_hash,
        detail::request_id_key_equal>;

    std::expected<void, sdk_error> bind_and_start() override {
        if (bound_.exchange(true, std::memory_order_acq_rel)) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor is already bound"});
        }
        std::lock_guard lock(mutex_);
        if (max_pending_ == 0) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Invalid manual executor limit"});
        }
        if (stopping_) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor is already stopped"});
        }
        finished_ = false;
        return {};
    }

    std::expected<void, sdk_error> enqueue(execution_request req) override {
        auto key = detail::request_id_key::from(req.id);
        if (!key || !req.call) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Invalid executor invocation"});
        }
        std::list<std::shared_ptr<work>> prepared;
        prepared.push_back(std::make_shared<work>(std::move(*key), std::move(req)));
        const auto key_copy = prepared.front()->key;
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor admission is closed"});
            }
            if (active_.contains(key_copy.view()) || pending_index_.contains(key_copy.view())) {
                return std::unexpected(sdk_error{sdk_errc::invalid_state, "Duplicate in-flight request ID"});
            }
            if (pending_.size() >= max_pending_) {
                return std::unexpected(sdk_error{sdk_errc::resource_exhausted, "Executor queue is full"});
            }
            pending_index_.emplace(key_copy, prepared.begin());
            pending_.splice(pending_.end(), prepared);
        }
        changed_.notify_one();
        return {};
    }

    void cancel(const json_rpc_id& id) noexcept override {
        const auto view = detail::request_id_key_view::from(id);
        if (!view) return;
        std::optional<std::stop_source> active_stop;
        std::list<std::shared_ptr<work>> discarded;
        {
            std::lock_guard lock(mutex_);
            if (const auto act = active_.find(*view); act != active_.end()) {
                active_stop = act->second->stop;
            } else if (const auto it = pending_index_.find(*view); it != pending_index_.end()) {
                discarded.splice(discarded.end(), pending_, it->second);
                pending_index_.erase(it);
            }
        }
        if (active_stop) active_stop->request_stop();
    }

    void stop() noexcept override {
        std::vector<std::stop_source> active_stops;
        std::list<std::shared_ptr<work>> discarded;
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            discarded.swap(pending_);
            pending_index_.clear();
            active_stops.reserve(active_.size());
            for (const auto& [k, item] : active_) {
                (void)k;
                active_stops.push_back(item->stop);
            }
            finished_ = (active_count_ == 0);
        }
        changed_.notify_all();
        for (auto& src : active_stops) src.request_stop();
    }

    std::expected<void, sdk_error> wait() override {
        std::unique_lock lock(mutex_);
        if (pump_scope::contains(this)) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Pump callback cannot wait for itself"});
        }
        if (stopping_ && active_count_ == 0) finished_ = true;
        changed_.wait(lock, [this] { return finished_; });
        return {};
    }

    std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) override {
        std::unique_lock lock(mutex_);
        if (pump_scope::contains(this)) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Pump callback cannot wait for itself"});
        }
        if (stopping_ && active_count_ == 0) finished_ = true;
        return changed_.wait_for(lock, (std::max)(timeout, std::chrono::milliseconds::zero()),
                                 [this] { return finished_; });
    }

    const std::size_t max_pending_;
    std::atomic<bool> bound_{false};
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::list<std::shared_ptr<work>> pending_;
    index_map pending_index_;
    active_map active_;
    std::size_t active_count_ = 0;
    bool stopping_;
    bool finished_;
};

} // namespace synapse

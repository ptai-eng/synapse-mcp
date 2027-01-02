#pragma once

#include <synapse/detail/server_events.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace synapse {

// Bounded worker pool with strict FIFO head-of-line barrier between
// tool_concurrency::concurrent and tool_concurrency::exclusive tasks.
// stop() noexcept never calls join(); join() runs solely in wait()/wait_for().
class thread_pool_executor final : public executor {
public:
    static constexpr std::size_t max_workers = 256;

    explicit thread_pool_executor(std::size_t worker_count, std::size_t max_pending = 64)
        : worker_count_(worker_count), max_pending_(max_pending) {}

    thread_pool_executor(const thread_pool_executor&) = delete;
    thread_pool_executor& operator=(const thread_pool_executor&) = delete;
    thread_pool_executor(thread_pool_executor&&) = delete;
    thread_pool_executor& operator=(thread_pool_executor&&) = delete;

    ~thread_pool_executor() override {
        stop();
        (void)wait();
    }

    [[nodiscard]] std::size_t pending_count() const noexcept override {
        std::lock_guard lock(mutex_);
        return pending_.size();
    }

private:
    struct work {
        detail::request_id_key key;
        std::stop_source stop;
        tool_concurrency concurrency = tool_concurrency::exclusive;
        request_context context;
        std::function<void(const request_context&)> call;
        std::unordered_map<
            detail::request_id_key,
            std::list<std::shared_ptr<work>>::iterator,
            detail::request_id_key_hash,
            detail::request_id_key_equal>::node_type saved_pending_node;

        work(detail::request_id_key k, execution_request req)
            : key(std::move(k)),
              concurrency(req.concurrency),
              context{std::move(req.id), stop.get_token(), std::move(req.progress),
                      req.deadline, detail::request_sink_handle::inactive()},
              call(std::move(req.call)) {}
    };

    struct active_entry {
        std::list<std::shared_ptr<work>>::iterator node;
        bool* rescheduled_out = nullptr;
    };

    using pending_map = std::unordered_map<
        detail::request_id_key,
        std::list<std::shared_ptr<work>>::iterator,
        detail::request_id_key_hash,
        detail::request_id_key_equal>;
    using active_map = std::unordered_map<
        detail::request_id_key,
        active_entry,
        detail::request_id_key_hash,
        detail::request_id_key_equal>;

    [[nodiscard]] bool can_dispatch_locked() const noexcept {
        if (pending_.empty()) return false;
        if (pending_.front()->concurrency == tool_concurrency::concurrent) {
            return active_exclusive_ == 0;
        }
        return active_exclusive_ == 0 && active_concurrent_ == 0;
    }

    [[nodiscard]] bool on_worker_locked() const noexcept {
        const auto self = std::this_thread::get_id();
        return std::find(worker_ids_.begin(), worker_ids_.end(), self) != worker_ids_.end();
    }

    static std::expected<void, sdk_error> self_wait_error() {
        return std::unexpected(sdk_error{sdk_errc::invalid_state, "Pool worker cannot wait for itself"});
    }

    std::expected<void, sdk_error> bind_and_start() override {
        if (bound_.exchange(true, std::memory_order_acq_rel)) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor is already bound"});
        }
        {
            std::lock_guard lock(mutex_);
            if (worker_count_ == 0 || worker_count_ > max_workers || max_pending_ == 0) {
                stopping_ = true;
                finished_ = true;
                return std::unexpected(sdk_error{sdk_errc::invalid_state, "Invalid thread pool limits"});
            }
            if (stopping_) {
                return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor is already stopped"});
            }
            started_ = true;
            finished_ = false;
            try {
                workers_.reserve(worker_count_);
                worker_ids_.reserve(worker_count_);
                for (std::size_t i = 0; i < worker_count_; ++i) {
                    workers_.emplace_back([this] { run(); });
                    worker_ids_.push_back(workers_.back().get_id());
                    ++active_workers_;
                }
            } catch (...) {
                // Ensure spawned workers see stopping_ and drain before wait().
                stopping_ = true;
                if (active_workers_ == 0) finished_ = true;
                changed_.notify_all();
                started_ = (active_workers_ > 0);
                // Unlock before joining partial workers.
            }
        }
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                // Fall through to join partial workers outside mutex_.
            } else {
                return {};
            }
        }
        (void)join();
        return std::unexpected(sdk_error{sdk_errc::resource_exhausted, "Cannot start thread pool workers"});
    }

    [[nodiscard]] bool supports_concurrent() const noexcept override { return true; }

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
            if (active_index_.contains(key_copy.view()) || pending_index_.contains(key_copy.view())) {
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

    // Zero-alloc atomic promotion of the active concurrent work node back to
    // the front of pending_ as exclusive (bypasses max_pending).
    bool reschedule_exclusive(const json_rpc_id& id) noexcept override {
        const auto view = detail::request_id_key_view::from(id);
        if (!view) return false;
        bool wake = false;
        {
            std::lock_guard lock(mutex_);
            if (stopping_) return false;
            const auto act = active_index_.find(*view);
            if (act == active_index_.end()) return false;
            const auto list_it = act->second.node;
            auto& item = *list_it;
            if (item->stop.stop_requested() || item->concurrency != tool_concurrency::concurrent) {
                return false;
            }
            item->concurrency = tool_concurrency::exclusive;
            if (act->second.rescheduled_out) *act->second.rescheduled_out = true;
            --active_concurrent_;
            pending_.splice(pending_.begin(), active_list_, list_it);
            item->saved_pending_node.mapped() = list_it;
            pending_index_.insert(std::move(item->saved_pending_node));
            active_index_.erase(act);
            wake = true;
        }
        if (wake) changed_.notify_all();
        return true;
    }

    void cancel(const json_rpc_id& id) noexcept override {
        const auto view = detail::request_id_key_view::from(id);
        if (!view) return;
        std::optional<std::stop_source> active_stop;
        std::list<std::shared_ptr<work>> discarded;
        bool wake = false;
        {
            std::lock_guard lock(mutex_);
            if (const auto act = active_index_.find(*view); act != active_index_.end()) {
                active_stop = (*act->second.node)->stop;
            } else if (const auto it = pending_index_.find(*view); it != pending_index_.end()) {
                discarded.splice(discarded.end(), pending_, it->second);
                pending_index_.erase(it);
                wake = !pending_.empty();
            }
        }
        if (wake) changed_.notify_all();
        if (active_stop) active_stop->request_stop();
    }

    // Never calls join().
    void stop() noexcept override {
        std::vector<std::stop_source> active_stops;
        std::list<std::shared_ptr<work>> discarded;
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            discarded.swap(pending_);
            pending_index_.clear();
            active_stops.reserve(active_list_.size());
            for (const auto& item : active_list_) active_stops.push_back(item->stop);
            if (!started_) finished_ = true;
        }
        changed_.notify_all();
        for (auto& src : active_stops) src.request_stop();
    }

    std::expected<void, sdk_error> wait() override {
        {
            std::unique_lock lock(mutex_);
            if (on_worker_locked()) return self_wait_error();
            if (!started_) return {};
            changed_.wait(lock, [this] { return finished_; });
        }
        return join();
    }

    std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) override {
        {
            std::unique_lock lock(mutex_);
            if (on_worker_locked()) return std::unexpected(self_wait_error().error());
            if (!started_) return true;
            if (!changed_.wait_for(lock, (std::max)(timeout, std::chrono::milliseconds::zero()),
                                   [this] { return finished_; })) {
                return false;
            }
        }
        if (auto result = join(); !result) return std::unexpected(result.error());
        return true;
    }

    std::expected<void, sdk_error> join() {
        std::lock_guard lock(join_mutex_);
        try {
            for (auto& worker : workers_) {
                if (worker.joinable()) worker.join();
            }
        } catch (const std::system_error&) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Thread pool join failed"});
        }
        return {};
    }

    void run() noexcept {
        for (;;) {
            std::shared_ptr<work> current;
            detail::request_id_key key_copy;
            tool_concurrency lane = tool_concurrency::exclusive;
            bool was_rescheduled = false;
            {
                std::unique_lock lock(mutex_);
                changed_.wait(lock, [this] { return stopping_ || can_dispatch_locked(); });
                if (stopping_) break;
                const auto list_it = pending_.begin();
                current = *list_it;
                lane = current->concurrency;
                try {
                    key_copy = current->key;
                    active_index_.emplace(key_copy, active_entry{list_it, &was_rescheduled});
                } catch (...) {
                    current.reset();
                    lock.unlock();
                    std::this_thread::yield();
                    continue;
                }
                if (const auto pit = pending_index_.find(key_copy.view()); pit != pending_index_.end()) {
                    current->saved_pending_node = pending_index_.extract(pit);
                }
                active_list_.splice(active_list_.end(), pending_, list_it);
                if (lane == tool_concurrency::concurrent) ++active_concurrent_;
                else ++active_exclusive_;
            }
            try {
                current->call(current->context);
            } catch (...) {
            }
            bool wake_all = false;
            bool wake_one = false;
            {
                std::lock_guard lock(mutex_);
                if (!was_rescheduled) {
                    if (lane == tool_concurrency::concurrent) --active_concurrent_;
                    else --active_exclusive_;
                    if (const auto act = active_index_.find(key_copy.view()); act != active_index_.end()) {
                        active_list_.erase(act->second.node);
                        active_index_.erase(act);
                    }
                }
                if (stopping_) {
                    wake_all = true;
                } else if (!pending_.empty()) {
                    if (active_exclusive_ == 0 &&
                        pending_.front()->concurrency == tool_concurrency::concurrent &&
                        pending_.size() > 1) {
                        wake_all = true;
                    } else if (can_dispatch_locked()) {
                        wake_one = true;
                    }
                }
            }
            current.reset();
            if (wake_all) changed_.notify_all();
            else if (wake_one) changed_.notify_one();
        }
        bool all_done = false;
        {
            std::lock_guard lock(mutex_);
            if (active_workers_ > 0) --active_workers_;
            if (active_workers_ == 0) {
                finished_ = true;
                all_done = true;
            }
        }
        if (all_done) changed_.notify_all();
    }

    const std::size_t worker_count_;
    const std::size_t max_pending_;
    std::atomic<bool> bound_{false};
    mutable std::mutex mutex_;
    std::mutex join_mutex_;
    std::condition_variable changed_;
    std::list<std::shared_ptr<work>> pending_;
    pending_map pending_index_;
    std::list<std::shared_ptr<work>> active_list_;
    active_map active_index_;
    std::size_t active_exclusive_ = 0;
    std::size_t active_concurrent_ = 0;
    std::size_t active_workers_ = 0;
    bool started_ = false;
    bool stopping_ = false;
    bool finished_ = true;
    std::vector<std::thread::id> worker_ids_;
    std::vector<std::thread> workers_;
};

} // namespace synapse

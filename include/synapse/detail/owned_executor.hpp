#pragma once

#include <synapse/detail/server_events.hpp>
#include <synapse/executor.hpp>
#include <synapse/handlers.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>

namespace synapse::detail {

// Construction starts the sole worker; there is no separate start operation.
// stop() closes admission permanently, discards queued invocations and requests
// active cancellation. wait() joins after stop; wait_for() never stops work.
// A zero pending limit creates an inert executor and enqueue reports invalid_state.
// The owner must outlive callbacks, and must not destroy this object on its worker.
class owned_executor {
public:
    using invocation = std::function<void(const request_context&)>;

    explicit owned_executor(std::size_t max_pending = 16)
        : max_pending_(max_pending), stopping_(max_pending == 0), finished_(max_pending == 0) {
        if (max_pending_ != 0) {
            pending_index_.reserve((std::min)(max_pending_, std::size_t{64}));
            worker_ = std::thread([this] { run(); });
        }
    }

    owned_executor(const owned_executor&) = delete;
    owned_executor& operator=(const owned_executor&) = delete;
    owned_executor(owned_executor&&) = delete;
    owned_executor& operator=(owned_executor&&) = delete;

    ~owned_executor() {
        stop();
        (void)wait();
    }

    std::expected<void, sdk_error> enqueue(json_rpc_id id, invocation call) {
        return enqueue(std::move(id), std::nullopt, std::nullopt, std::move(call));
    }

    std::expected<void, sdk_error> enqueue(json_rpc_id id,
                                           std::optional<progress_token> progress,
                                           invocation call) {
        return enqueue(std::move(id), std::move(progress), std::nullopt, std::move(call));
    }

    std::expected<void, sdk_error> enqueue(json_rpc_id id,
                                           std::optional<progress_token> progress,
                                           std::optional<std::chrono::steady_clock::time_point> deadline,
                                           invocation call) {
        auto key = request_id_key::from(id);
        if (!key || !call) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Invalid executor invocation"});
        }
        // Construct work (including stop state), list node, key, and map node
        // outside mutex_ so capture destructors can re-enter even on failure/rejection.
        std::list<std::shared_ptr<work>> prepared;
        prepared.push_back(std::make_shared<work>(
            std::move(*key), std::move(id), std::move(progress), deadline, std::move(call)));
        index_map prepared_index;
        prepared_index.emplace(prepared.front()->key, prepared.begin());
        auto index_node = prepared_index.extract(prepared_index.begin());
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor admission is closed"});
            }
            if ((active_ && active_->key == index_node.key()) || pending_index_.contains(index_node.key().view())) {
                return std::unexpected(sdk_error{sdk_errc::invalid_state, "Duplicate in-flight request ID"});
            }
            if (pending_.size() >= max_pending_) {
                return std::unexpected(sdk_error{sdk_errc::resource_exhausted, "Executor queue is full"});
            }
            // Strong exception safety: insert pre-allocated node before noexcept splice.
            pending_index_.insert(std::move(index_node));
            pending_.splice(pending_.end(), prepared);
        }
        changed_.notify_one();
        return {};
    }

    void cancel(const json_rpc_id& id) noexcept {
        const auto view = request_id_key_view::from(id);
        if (!view) return;
        std::optional<std::stop_source> active_stop;
        std::list<std::shared_ptr<work>> discarded;
        {
            std::lock_guard lock(mutex_);
            if (active_ && active_->key.view().kind == view->kind &&
                active_->key.view().number == view->number &&
                active_->key.view().text == view->text) {
                active_stop = active_->stop;
            } else if (const auto it = pending_index_.find(*view); it != pending_index_.end()) {
                discarded.splice(discarded.end(), pending_, it->second);
                pending_index_.erase(it);
            }
        }
        if (active_stop) active_stop->request_stop();
    }

    void stop() noexcept {
        std::optional<std::stop_source> active_stop;
        std::list<std::shared_ptr<work>> discarded;
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            discarded.swap(pending_);
            pending_index_.clear();
            if (active_) active_stop = active_->stop;
        }
        changed_.notify_all();
        if (active_stop) active_stop->request_stop();
    }

    std::expected<void, sdk_error> wait() {
        {
            std::unique_lock lock(mutex_);
            if (on_worker()) return self_wait_error();
            changed_.wait(lock, [this] { return finished_; });
        }
        return join();
    }

    std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds duration) {
        {
            std::unique_lock lock(mutex_);
            if (on_worker()) return std::unexpected(self_wait_error().error());
            if (!changed_.wait_for(lock, duration, [this] { return finished_; })) return false;
        }
        if (auto result = join(); !result) return std::unexpected(result.error());
        return true;
    }

    [[nodiscard]] std::size_t pending_count() const noexcept {
        std::lock_guard lock(mutex_);
        return pending_.size();
    }

private:
    struct work {
        request_id_key key;
        std::stop_source stop;
        request_context context;
        invocation call;

        work(request_id_key k, json_rpc_id id, std::optional<progress_token> progress,
             std::optional<std::chrono::steady_clock::time_point> deadline, invocation value)
            : key(std::move(k)),
              context{std::move(id), stop.get_token(), std::move(progress),
                      deadline, detail::request_sink_handle::inactive()},
              call(std::move(value)) {}
    };

    using index_map = std::unordered_map<
        request_id_key,
        std::list<std::shared_ptr<work>>::iterator,
        request_id_key_hash,
        request_id_key_equal>;

    bool on_worker() const noexcept {
        return !finished_ && worker_id_ == std::this_thread::get_id();
    }

    static std::expected<void, sdk_error> self_wait_error() {
        return std::unexpected(sdk_error{sdk_errc::invalid_state, "Worker cannot wait for itself"});
    }

    std::expected<void, sdk_error> join() {
        std::lock_guard lock(join_mutex_);
        try {
            if (worker_.joinable()) worker_.join();
        } catch (const std::system_error&) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor join failed"});
        }
        return {};
    }

    void run() noexcept {
        {
            std::lock_guard lock(mutex_);
            worker_id_ = std::this_thread::get_id();
        }
        for (;;) {
            std::shared_ptr<work> current;
            {
                std::unique_lock lock(mutex_);
                changed_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
                if (stopping_) break;
                current = std::move(pending_.front());
                pending_.pop_front();
                if (const auto pit = pending_index_.find(current->key.view()); pit != pending_index_.end()) {
                    pending_index_.erase(pit);
                }
                active_ = current;
            }
            try {
                current->call(current->context);
            } catch (...) {
            }
            {
                std::lock_guard lock(mutex_);
                active_.reset();
            }
            current.reset();
        }
        {
            std::lock_guard lock(mutex_);
            finished_ = true;
        }
        changed_.notify_all();
    }

    const std::size_t max_pending_;
    mutable std::mutex mutex_;
    std::mutex join_mutex_;
    std::condition_variable changed_;
    std::list<std::shared_ptr<work>> pending_;
    index_map pending_index_;
    std::shared_ptr<work> active_;
    bool stopping_;
    bool finished_;
    std::thread::id worker_id_;
    std::thread worker_;
};

// Adapts owned_executor to the public synapse::executor seam without changing
// owned_executor's direct-start constructor used by tests/owned_executor.cpp.
class owned_executor_adapter final : public ::synapse::executor {
public:
    explicit owned_executor_adapter(std::size_t max_pending) : max_pending_(max_pending) {}

    std::expected<void, sdk_error> bind_and_start() override {
        if (bound_.exchange(true, std::memory_order_acq_rel)) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor is already bound"});
        }
        if (max_pending_ == 0) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Invalid executor pending limit"});
        }
        try {
            inner_.emplace(max_pending_);
            return {};
        } catch (...) {
            return std::unexpected(sdk_error{sdk_errc::resource_exhausted, "Cannot start executor worker"});
        }
    }

    std::expected<void, sdk_error> enqueue(execution_request req) override {
        if (!inner_) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor is not started"});
        }
        return inner_->enqueue(std::move(req.id), std::move(req.progress), req.deadline, std::move(req.call));
    }

    void cancel(const json_rpc_id& id) noexcept override {
        if (inner_) inner_->cancel(id);
    }

    void stop() noexcept override {
        if (inner_) inner_->stop();
    }

    std::expected<void, sdk_error> wait() override {
        if (!inner_) return {};
        return inner_->wait();
    }

    std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) override {
        if (!inner_) return true;
        return inner_->wait_for(timeout);
    }

    [[nodiscard]] std::size_t pending_count() const noexcept override {
        return inner_ ? inner_->pending_count() : 0;
    }

private:
    std::size_t max_pending_;
    std::atomic<bool> bound_{false};
    std::optional<owned_executor> inner_;
};

} // namespace synapse::detail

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
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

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
            const std::size_t initial = (std::min)(max_pending_, std::size_t{64});
            slots_.resize(next_pow2(initial * 2));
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
        if (std::holds_alternative<std::nullptr_t>(id) || !call) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Invalid executor invocation"});
        }
        // Construct work (including stop state) and list node outside mutex_ so
        // capture destructors can re-enter even on failure/rejection.
        // For max_pending_ <= 64 the flat open-addressing index is pre-sized in
        // the constructor, so admission allocates nothing under mutex_.
        std::list<std::shared_ptr<work>> prepared;
        prepared.push_back(std::make_shared<work>(
            std::move(id), std::move(progress), deadline, std::move(call)));
        const auto view = request_id_key_view::from(prepared.front()->context.id);
        const std::size_t hash = request_id_key_hash{}(*view);
        std::vector<index_slot> grown;
        for (;;) {
            std::size_t need_capacity = 0;
            {
                std::lock_guard lock(mutex_);
                if (stopping_) {
                    return std::unexpected(sdk_error{sdk_errc::invalid_state, "Executor admission is closed"});
                }
                if ((active_ && same_view(active_->context.id, *view)) || find_slot(*view, hash) != kNoSlot) {
                    return std::unexpected(sdk_error{sdk_errc::invalid_state, "Duplicate in-flight request ID"});
                }
                if (pending_.size() >= max_pending_) {
                    return std::unexpected(sdk_error{sdk_errc::resource_exhausted, "Executor queue is full"});
                }
                if (occupied_ + 1 <= slots_.size() / 2) {
                    insert_slot(hash, prepared.begin());
                    pending_.splice(pending_.end(), prepared);
                    break;
                }
                const std::size_t needed = (occupied_ + 1) > (std::numeric_limits<std::size_t>::max)() / 2
                    ? (std::numeric_limits<std::size_t>::max)()
                    : (occupied_ + 1) * 2;
                if (grown.size() / 2 >= occupied_ + 1) {
                    rehash_with(grown);
                    insert_slot(hash, prepared.begin());
                    pending_.splice(pending_.end(), prepared);
                    break;
                }
                need_capacity = next_pow2(needed);
            }
            grown.assign(need_capacity, index_slot{});
        }
        changed_.notify_one();
        return {};
    }

    void cancel(const json_rpc_id& id) noexcept {
        const auto view = request_id_key_view::from(id);
        if (!view) return;
        const std::size_t hash = request_id_key_hash{}(*view);
        std::optional<std::stop_source> active_stop;
        std::list<std::shared_ptr<work>> discarded;
        {
            std::lock_guard lock(mutex_);
            if (active_ && same_view(active_->context.id, *view)) {
                active_stop = active_->stop;
            } else if (const auto slot = find_slot(*view, hash); slot != kNoSlot) {
                auto entry = slots_[slot].entry;
                erase_at(slot);
                discarded.splice(discarded.end(), pending_, entry);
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
            slots_.clear();
            occupied_ = 0;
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
        std::stop_source stop;
        request_context context;
        invocation call;

        work(json_rpc_id id, std::optional<progress_token> progress,
             std::optional<std::chrono::steady_clock::time_point> deadline, invocation value)
            : context{std::move(id), stop.get_token(), std::move(progress),
                      deadline, detail::request_sink_handle::inactive()},
              call(std::move(value)) {}
    };

    // Flat linear-probing index with Knuth Algorithm R backward-shift deletion.
    // Avoids std::unordered_map debug-proxy bad_alloc hazards (MSVC STL #6597)
    // and avoids duplicating request_id_key strings while preserving O(1) lookup.
    struct index_slot {
        bool occupied = false;
        std::size_t hash = 0;
        std::list<std::shared_ptr<work>>::iterator entry;
    };

    static constexpr std::size_t kNoSlot = (std::numeric_limits<std::size_t>::max)();

    static std::size_t next_pow2(std::size_t target) noexcept {
        std::size_t value = 2;
        while (value < target && value <= (std::numeric_limits<std::size_t>::max)() / 2) {
            value *= 2;
        }
        return value;
    }

    static bool same_view(const json_rpc_id& id, const request_id_key_view& view) noexcept {
        const auto lhs = request_id_key_view::from(id);
        return lhs && lhs->kind == view.kind && lhs->number == view.number && lhs->text == view.text;
    }

    std::size_t find_slot(const request_id_key_view& view, std::size_t hash) const noexcept {
        if (slots_.empty()) return kNoSlot;
        const std::size_t mask = slots_.size() - 1;
        std::size_t index = hash & mask;
        while (slots_[index].occupied) {
            if (slots_[index].hash == hash && same_view((*slots_[index].entry)->context.id, view)) {
                return index;
            }
            index = (index + 1) & mask;
        }
        return kNoSlot;
    }

    void insert_slot(std::size_t hash, std::list<std::shared_ptr<work>>::iterator entry) noexcept {
        const std::size_t mask = slots_.size() - 1;
        std::size_t index = hash & mask;
        while (slots_[index].occupied) {
            index = (index + 1) & mask;
        }
        slots_[index].occupied = true;
        slots_[index].hash = hash;
        slots_[index].entry = entry;
        ++occupied_;
    }

    void erase_at(std::size_t hole) noexcept {
        const std::size_t mask = slots_.size() - 1;
        slots_[hole].occupied = false;
        slots_[hole].entry = {};
        --occupied_;
        std::size_t cursor = (hole + 1) & mask;
        while (slots_[cursor].occupied) {
            const std::size_t ideal = slots_[cursor].hash & mask;
            const bool move_back = (hole <= cursor)
                ? (ideal <= hole || ideal > cursor)
                : (ideal <= hole && ideal > cursor);
            if (move_back) {
                slots_[hole] = slots_[cursor];
                slots_[cursor].occupied = false;
                slots_[cursor].entry = {};
                hole = cursor;
            }
            cursor = (cursor + 1) & mask;
        }
    }

    void rehash_with(std::vector<index_slot>& buffer) noexcept {
        slots_.swap(buffer);
        occupied_ = 0;
        for (auto& slot : buffer) {
            if (slot.occupied) {
                insert_slot(slot.hash, slot.entry);
                slot.occupied = false;
                slot.entry = {};
            }
        }
    }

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
                if (const auto view = request_id_key_view::from(pending_.front()->context.id)) {
                    const std::size_t hash = request_id_key_hash{}(*view);
                    if (const auto slot = find_slot(*view, hash); slot != kNoSlot) {
                        erase_at(slot);
                    }
                }
                current = std::move(pending_.front());
                pending_.pop_front();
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
    std::vector<index_slot> slots_;
    std::size_t occupied_ = 0;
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

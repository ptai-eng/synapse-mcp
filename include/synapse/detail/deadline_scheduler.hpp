#pragma once

#include <synapse/detail/server_events.hpp>
#include <synapse/errors.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace synapse::detail {

// Lazy cooperative deadline timer: spawns zero threads and zero wakeups until
// a request with an effective deadline is scheduled. stop() never calls join().
class deadline_scheduler {
public:
    using clock_fn = std::function<std::chrono::steady_clock::time_point()>;
    using expire_fn = std::function<void(const std::shared_ptr<deadline_entry>&)>;

    deadline_scheduler(clock_fn now_fn, expire_fn on_expire)
        : now_fn_(std::move(now_fn)), on_expire_(std::move(on_expire)) {}

    deadline_scheduler(const deadline_scheduler&) = delete;
    deadline_scheduler& operator=(const deadline_scheduler&) = delete;
    deadline_scheduler(deadline_scheduler&&) = delete;
    deadline_scheduler& operator=(deadline_scheduler&&) = delete;

    ~deadline_scheduler() {
        stop();
        (void)wait();
    }

    // Schedules entry unless stop() has already begun; refuses to lazily spawn after stop().
    bool schedule(std::chrono::steady_clock::time_point deadline,
                  const std::shared_ptr<deadline_entry>& entry) noexcept {
        if (!entry) return false;
        try {
            std::lock_guard lock(mutex_);
            if (stopping_) return false;
            if (!started_) {
                started_ = true;
                finished_ = false;
                try {
                    timer_ = std::thread([this] { run(); });
                    timer_id_ = timer_.get_id();
                } catch (...) {
                    started_ = false;
                    finished_ = true;
                    return false;
                }
            }
            heap_.push(heap_item{deadline, ++seq_, entry});
        } catch (...) {
            return false;
        }
        cv_.notify_all();
        return true;
    }

    static void disarm(const std::shared_ptr<deadline_entry>& entry) noexcept {
        if (entry) entry->disarmed.store(true, std::memory_order_release);
    }

    // Never joins; clears pending heap entries outside the lock.
    void stop() noexcept {
        std::priority_queue<heap_item, std::vector<heap_item>, heap_compare> discarded;
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            discarded.swap(heap_);
            if (!started_) finished_ = true;
        }
        cv_.notify_all();
    }

    std::expected<void, sdk_error> wait() {
        {
            std::unique_lock lock(mutex_);
            if (on_timer_thread()) return self_wait_error();
            if (!started_) return {};
            cv_.wait(lock, [this] { return finished_; });
        }
        return join();
    }

    std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) {
        {
            std::unique_lock lock(mutex_);
            if (on_timer_thread()) return std::unexpected(self_wait_error().error());
            if (!started_) return true;
            if (!cv_.wait_for(lock, (std::max)(timeout, std::chrono::milliseconds::zero()),
                              [this] { return finished_; })) {
                return false;
            }
        }
        if (auto result = join(); !result) return std::unexpected(result.error());
        return true;
    }

#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
    void wake_for_test() noexcept {
        {
            std::lock_guard lock(mutex_);
            ++wake_epoch_;
        }
        cv_.notify_all();
    }
#endif

private:
    struct heap_item {
        std::chrono::steady_clock::time_point deadline;
        std::uint64_t seq = 0;
        std::weak_ptr<deadline_entry> entry;
    };

    struct heap_compare {
        bool operator()(const heap_item& a, const heap_item& b) const noexcept {
            if (a.deadline != b.deadline) return a.deadline > b.deadline;
            return a.seq > b.seq;
        }
    };

    bool on_timer_thread() const noexcept {
        return started_ && !finished_ && timer_id_ == std::this_thread::get_id();
    }

    static std::expected<void, sdk_error> self_wait_error() {
        return std::unexpected(sdk_error{sdk_errc::invalid_state, "Deadline timer cannot wait for itself"});
    }

    std::expected<void, sdk_error> join() {
        std::lock_guard lock(join_mutex_);
        try {
            if (timer_.joinable()) timer_.join();
        } catch (const std::system_error&) {
            return std::unexpected(sdk_error{sdk_errc::invalid_state, "Deadline scheduler join failed"});
        }
        return {};
    }

    void run() noexcept {
        for (;;) {
            std::shared_ptr<deadline_entry> expired;
            {
                std::unique_lock lock(mutex_);
                while (!stopping_ && !heap_.empty()) {
                    auto locked = heap_.top().entry.lock();
                    if (!locked || locked->disarmed.load(std::memory_order_acquire)) {
                        heap_.pop();
                        continue;
                    }
                    break;
                }
                if (stopping_) break;
                if (heap_.empty()) {
                    cv_.wait(lock, [this] { return stopping_ || !heap_.empty(); });
                    continue;
                }
                const auto next_deadline = heap_.top().deadline;
                lock.unlock();
                std::chrono::steady_clock::time_point now{};
                try {
                    now = now_fn_();
                } catch (...) {
                    now = std::chrono::steady_clock::now();
                }
                lock.lock();
                if (stopping_) break;
                if (heap_.empty()) continue;
                const auto current_top = heap_.top().deadline;
                if (current_top != next_deadline) continue;
                const auto top_seq = heap_.top().seq;
#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
                const auto seen_epoch = wake_epoch_;
#endif
                if (now < current_top) {
                    const auto diff = current_top - now;
                    constexpr auto max_sleep = std::chrono::duration_cast<
                        std::chrono::steady_clock::duration>(std::chrono::hours(24));
                    const auto clamped = (diff > max_sleep) ? max_sleep : diff;
                    cv_.wait_for(lock, clamped, [this, top_seq
#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
                        , seen_epoch
#endif
                    ] {
                        return stopping_ || heap_.empty() || heap_.top().seq != top_seq
#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
                            || wake_epoch_ != seen_epoch
#endif
                            ;
                    });
                    continue;
                }
                auto weak = heap_.top().entry;
                heap_.pop();
                expired = weak.lock();
                if (!expired || expired->disarmed.load(std::memory_order_acquire)) {
                    expired.reset();
                    continue;
                }
                expired->timed_out.store(true, std::memory_order_release);
            }
            if (expired && on_expire_) {
                try {
                    on_expire_(expired);
                } catch (...) {
                }
            }
        }
        {
            std::lock_guard lock(mutex_);
            finished_ = true;
        }
        cv_.notify_all();
    }

    clock_fn now_fn_;
    expire_fn on_expire_;
    std::mutex mutex_;
    std::mutex join_mutex_;
    std::condition_variable cv_;
    std::priority_queue<heap_item, std::vector<heap_item>, heap_compare> heap_;
    std::uint64_t seq_ = 0;
#ifdef SYNAPSE_DEADLINE_TEST_HOOKS
    std::uint64_t wake_epoch_ = 0;
#endif
    bool started_ = false;
    bool stopping_ = false;
    bool finished_ = true;
    std::thread::id timer_id_;
    std::thread timer_;
};

} // namespace synapse::detail

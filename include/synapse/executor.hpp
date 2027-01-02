#pragma once

#include <synapse/handlers.hpp>

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <optional>

namespace synapse {

class server;

enum class tool_concurrency { exclusive, concurrent };

struct execution_request {
    json_rpc_id id;
    std::optional<progress_token> progress = std::nullopt;
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt;
    tool_concurrency concurrency = tool_concurrency::exclusive;
    std::function<void(const request_context&)> call;
};

// Internal seam consumed by synapse::server. Instances are single-use per
// server lifecycle (enforced via an atomic bound_ flag) and passed via
// std::shared_ptr<executor>. stop() noexcept must never call join().
class executor {
public:
    virtual ~executor() = default;
    executor(const executor&) = delete;
    executor& operator=(const executor&) = delete;

protected:
    executor() = default;

private:
    friend class server;
    virtual std::expected<void, sdk_error> bind_and_start() = 0;
    virtual std::expected<void, sdk_error> enqueue(execution_request req) = 0;
    [[nodiscard]] virtual bool supports_concurrent() const noexcept { return false; }
    // Monotonic single-shot concurrent -> exclusive promotion; bypasses max_pending
    // because the request is already admitted in server::inflight_.
    virtual bool reschedule_exclusive(const json_rpc_id& id) noexcept {
        (void)id;
        return false;
    }
    virtual void cancel(const json_rpc_id& id) noexcept = 0;
    virtual void stop() noexcept = 0;
    virtual std::expected<void, sdk_error> wait() = 0;
    virtual std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) = 0;
    [[nodiscard]] virtual std::size_t pending_count() const noexcept = 0;
};

} // namespace synapse

#include <synapse/detail/manual_executor.hpp>
#include <synapse/detail/thread_pool_executor.hpp>

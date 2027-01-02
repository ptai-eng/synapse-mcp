# ADR-008: Pluggable executors, per-tool policies, cooperative deadlines, observer hooks, and benchmarked hot-path optimizations

- Status: Accepted (Phase 1 adversarial review resolved; Phase 0 baseline locked in [v0.7.0-benchmarks.md](../verification/v0.7.0-benchmarks.md))
- Date: 2027-01-01
- Applies to: Synapse MCP `v0.7.0` and subsequent `0.x` releases until superseded
- Supersedes: Single-worker-only execution clause and worker-only `allow_tool` thread/active-sinks clauses of [ADR-002](0002-runtime-ownership.md) (narrow opt-in scope only; default `server_options::executor == nullptr` preserves `detail::owned_executor` behavior). All other invariants of `ADR-001` through `ADR-007` remain in force.
- Related: [ADR-001](0001-product-and-protocol.md), [ADR-002](0002-runtime-ownership.md), [ADR-003](0003-schema-validation.md), [ADR-004](0004-schema-qualification-corrections.md), [ADR-005](0005-packaging-platforms-security-policy.md), [ADR-006](0006-rich-static-surface.md), [ADR-007](0007-notifications-and-dynamic-capabilities.md), [constitution](../../.specify/memory/constitution.md), [ROADMAP](../../ROADMAP.md)

## Context

`v0.6.0` ([ADR-007](0007-notifications-and-dynamic-capabilities.md)) delivered dynamic snapshot-swap registry updates, notifications, and resource subscriptions while keeping a single owned worker thread (`detail::owned_executor`), global-only tool rate limiting, no per-tool concurrency cap or cooperative deadline enforcement, no public telemetry hook, and three unoptimized hot paths (`valid_text` via `nlohmann::json::dump()`, `compiled_schema::validate` via `dump() -> parse()`, and two-pass frame sizing/encoding).

Native embedded hosts require four capabilities in `v0.7.0`:

1. **Pluggable execution models:** pump-driven execution (`manual_executor`) for GUI/game-loop/CAD threads and opt-in bounded parallel execution (`thread_pool_executor`) for independent read-only tools, while preserving safe sequential defaults.
2. **Per-tool admission policies and cooperative deadlines:** independent concurrency limits, per-tool token buckets layered atomically with global quotas, and SLA deadlines covering queue wait plus execution without spawning idle timer threads.
3. **Zero-overhead telemetry:** an opt-in observer hook emitting sanitized lifecycle/RPC/admission/registry events strictly outside internal locks.
4. **Measured hot-path performance:** eliminating redundant allocations and double serialization only after capturing reproducible `v0.6.0` (`622a773`) baselines (Constitution §5), guarded by 100% differential oracle tests and full Draft 2020-12 compliance (`1,302/1,302`, `0` skips).

Per [Constitution §4](../../.specify/memory/constitution.md), this ADR formally records the narrow supersede of `ADR-002`, the global lock hierarchy, shutdown invariants, migration impacts, upstream `jsoncons` qualification audit, and `2026-07-28` era mapping before core edits begin.

## Decision

### Preserved hard invariants

1. **Header-only C++23 core and zero new third-party dependencies (`Constitution §2`):** `synapse::mcp` keeps the exact pinned set (`nlohmann/json 3.11.3`, patched `jsoncons v1.10.0`, `SRELL 2026.07`).
2. **Safe default runtime (`ADR-002`):** When `server_options::executor == nullptr`, `server` instantiates `detail::owned_executor` (one owned worker, sequential FIFO). When `tool_policy` is omitted, tools default to `tool_concurrency::exclusive`.
3. **Aggregate public structs and `request_context` v2 layout (`ADR-006`):** Every public configuration, policy, descriptor, and observer event struct remains a C++23 aggregate (`std::is_aggregate_v<T> == true`). `request_context` keeps its exact five data members (`id`, `stop`, `progress`, `deadline`, `sinks`) and gains only a non-data helper `deadline_exceeded() const noexcept`.
4. **Cooperative cancellation and non-blocking `stop() noexcept` (`ADR-002`):** `stop() noexcept` never calls `join()` and never invokes user callbacks under locks. Every `join()` executes solely in `wait()`/`wait_for()` with self-wait guards. Synapse never detaches threads or forcibly kills non-cooperative handlers.
5. **Narrow `ADR-002` supersede:**
   - Execution may run on an opt-in `manual_executor` (caller pump thread) or `thread_pool_executor` (bounded worker pool) when `server_options::executor != nullptr`.
   - `options_.allow_tool` is serialized across workers via `policy_.allow_mutex_` (0 lock when `allow_tool == nullptr`), protected by a `thread_local` re-entrancy guard, and receives `safe_context` with `sinks = detail::request_sink_handle::inactive()` to prevent pre-admission notification leakage and re-entrancy deadlocks. (Intentional behavior change documented in `docs/migration/v0.6-to-v0.7.md`.)
   - `options_.now` must be thread-safe when used with `thread_pool_executor`.
6. **File-size modularity:** `include/synapse/server.hpp` stays strictly `< 800` lines (target `~600–680` lines) via extraction of `detail/server_events.hpp` and `detail/server_subscriptions.hpp`.
7. **Non-goals (`v0.7.0`):** No public `synapse::transport` concept or protocol-router extraction (`v0.8.0` / `ADR-009`), no `2026-07-28` wire negotiation (`v0.9.0` / `ADR-010`), no Streamable HTTP (`v0.10.0` / `ADR-011`), and no removal of deprecated v0.2 experimental headers (`v0.11.0`).

---

## 1. Executor Seam & Ownership (`include/synapse/executor.hpp`)

One enum — `synapse::tool_concurrency { exclusive, concurrent }` — governs both `tool_policy` and `execution_request`.

Ownership passes through `std::shared_ptr<executor>` on `server_options` (preserving aggregate status and eliminating use-after-free). Each executor instance carries an atomic single-use `bound_` flag: attaching the same instance to a second `server` lifecycle returns `sdk_errc::invalid_state`, and stopped instances are not reusable.

```cpp
namespace synapse {

enum class tool_concurrency { exclusive, concurrent };

struct execution_request {
    json_rpc_id id;
    std::optional<progress_token> progress = std::nullopt;
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt;
    tool_concurrency concurrency = tool_concurrency::exclusive;
    std::function<void(const request_context&)> call;
};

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
    // Moves the existing shared_ptr<work> from active_ to front of pending_ so
    // stop_source, deadline, call, and completion RAII are preserved.
    virtual bool reschedule_exclusive(const json_rpc_id& id) noexcept { (void)id; return false; }
    virtual void cancel(const json_rpc_id& id) noexcept = 0;
    virtual void stop() noexcept = 0;
    virtual std::expected<void, sdk_error> wait() = 0;
    virtual std::expected<bool, sdk_error> wait_for(std::chrono::milliseconds timeout) = 0;
    [[nodiscard]] virtual std::size_t pending_count() const noexcept = 0;
};

} // namespace synapse
```

Three implementations satisfy this seam (`detail::owned_executor` keeps its existing direct-start constructor and public `enqueue(id, ...)` API intact for `tests/owned_executor.cpp`; `server` wraps it via a thin `detail::owned_executor_adapter` implementing `synapse::executor`):

| Adapter | Header | Thread domain | Scheduling semantics | `stop() noexcept` vs `wait()` / `wait_for()` |
|---|---|---|---|---|
| `detail::owned_executor` *(default via `owned_executor_adapter`)* | `detail/owned_executor.hpp` | 1 owned worker | Strict sequential FIFO (matches `v0.6.0`); `supports_concurrent() == false` | `stop()` closes admission, discards queued work off-lock, requests active stop. `wait()`/`wait_for()` checks `on_worker()`, then joins |
| `synapse::manual_executor` | `executor.hpp` + `detail/manual_executor.hpp` | Application thread via `poll_one()` / `drain(max_tasks)` | Sequential per pump call; `supports_concurrent() == false`; `wait_for_work(timeout)` blocks on CV with `0 Hz` idle wakeup | `stop()` closes admission, discards queued work off-lock, requests active stop, sets `finished_ = (active_count_ == 0)`, notifies all. `wait()`/`wait_for()` checks `thread_local` active-pump guard (returns `invalid_state` if self-waiting) and waits for `finished_` (returns immediately when no task is active so `~server()` never hangs if unpumped) |
| `synapse::thread_pool_executor` | `executor.hpp` + `detail/thread_pool_executor.hpp` | `worker_count` threads (`1..256`), started in `bind_and_start()` | `supports_concurrent() == true`. **Strict FIFO head-of-line barrier:** a `concurrent` head dispatches when `active_exclusive_ == 0`; an `exclusive` head waits until `active_exclusive_ == 0 && active_concurrent_ == 0` (prevents writer starvation; zero locks held during user code). `reschedule_exclusive(id)` atomically moves the existing `std::shared_ptr<work>` from `active_` to front of `pending_` as `exclusive`, sets `work->rescheduled` so the original worker skips decrementing `active_concurrent_` (zero double-decrement, never touches `work` after unlock), and returns `false` if `stopping_` or `work->stop.stop_requested()` | `stop() noexcept` ONLY closes admission, swaps queued work out to destroy off-lock, copies active `std::stop_source` handles to cancel off-lock, and calls `notify_all()` — **never calls `join()`**. All `join()` runs inside `wait()`/`wait_for()` behind `on_worker()` checking every pool worker thread ID. `~thread_pool_executor()` calls `stop(); (void)wait();` |

**Validation:** `thread_pool_executor` rejects `worker_count == 0`, `worker_count > 256`, or `max_pending == 0` fail-closed with `sdk_errc::invalid_state` at `bind_and_start()` (or marks itself inert if constructed invalid). `manual_executor` rejects `max_pending == 0`.

**Destruction & wait order:** `server::wait()` and `server::wait_for(timeout)` check `callback_scope::contains(this)` first, then wait in strict order without holding `server::mutex_`: `transport` → `executor` → `deadline_scheduler`. `~server()` calls `stop(); (void)wait();`.

---

## 2. Per-Tool Policies, Admission Order & Live-Snapshot Lane Promotion

### 2.1 Public aggregates (`include/synapse/server_options.hpp`)

Wire descriptor `synapse::tool` is unchanged. Local execution policies are separate pure aggregates:

```cpp
struct tool_rate_limit {
    std::size_t burst = 0;            // > 0
    double requests_per_second = 0.0; // > 0, finite
};

struct tool_policy {
    tool_concurrency concurrency = tool_concurrency::exclusive;
    std::optional<std::size_t> max_concurrency = std::nullopt; // >= 1; <= 1 if exclusive
    std::optional<tool_rate_limit> rate_limit = std::nullopt;
    std::optional<std::chrono::milliseconds> deadline = std::nullopt; // > 0ms; overrides default_tool_deadline
};
```

Appended defaulted members on `server_options`:

- `std::shared_ptr<executor> executor = nullptr;`
- `std::shared_ptr<server_observer> observer = nullptr;`
- `std::optional<std::chrono::milliseconds> default_tool_deadline = std::nullopt;`

Additive overloads on `server` and `registry_batch`:

- `register_tool(tool, tool_handler, tool_policy)` and `register_tool(tool, tool_handler, schema_catalog, tool_policy)`
- `replace_tool(tool, tool_handler, tool_policy)` and `replace_tool(tool, tool_handler, schema_catalog, tool_policy)`
- Matching `registry_batch` methods.

Helper on `request_context` (no new data member; reads wall `std::chrono::steady_clock::now()` because the 5-member aggregate cannot store `options_.now`. Callers using a non-wall fake clock via `SYNAPSE_DEADLINE_TEST_HOOKS` should check `stop_requested()` or anchor the fake clock near `steady_clock::now()`):

```cpp
[[nodiscard]] bool deadline_exceeded() const noexcept {
    return deadline.has_value() && std::chrono::steady_clock::now() >= *deadline;
}
```

### 2.2 Registration and startup validation

Fail-closed with `sdk_errc::invalid_state` (no partial registry mutation) when:
- `max_concurrency.has_value() && *max_concurrency == 0`
- `concurrency == tool_concurrency::exclusive && max_concurrency.has_value() && *max_concurrency > 1`
- `deadline.has_value() && *deadline <= std::chrono::milliseconds::zero()`
- `default_tool_deadline.has_value() && *default_tool_deadline <= std::chrono::milliseconds::zero()`
- `rate_limit.has_value() && (rate_limit->burst == 0 || !std::isfinite(rate_limit->requests_per_second) || rate_limit->requests_per_second <= 0.0)`

### 2.3 Deadline formula and anchor (`t0`)

- **Fallback (non-additive):** `effective_timeout = policy.deadline.has_value() ? policy.deadline : options_.default_tool_deadline;` (`std::nullopt` = no deadline).
- **Anchor:** Computed at request admit inside `server::receive()` via `const auto t0 = options_.now(); deadline_tp = t0 + *effective_timeout;`. Queue wait time therefore counts toward the end-to-end SLA budget; requests already expired before a worker or manual pump begins execution skip the handler and return `-32055`.

### 2.4 Live-snapshot scheduling & monotonic `reschedule_exclusive`

To preserve 100% of `v0.6.0` dynamic registry semantics (`replace_tool` / `unregister_tool` taking effect for queued requests) while preventing concurrent execution of newly `exclusive` tools:

1. In `server::receive()`, read `snapshot_.load(std::memory_order_acquire)` strictly as a **scheduling hint** to extract `concurrency` and `effective_timeout`.
2. When a worker starts executing `tools/call`, it loads the **live** `snapshot_.load(std::memory_order_acquire)`.
   - Entry missing → return `-32602`.
   - Scheduled `exclusive`, live `concurrent` → safe to run immediately (`exclusive` is strictly stronger).
   - Scheduled `concurrent`, live `exclusive` (and `executor_->supports_concurrent() == true`) → worker MUST NOT run concurrently. It calls `executor_->reschedule_exclusive(req.id)` (moving the existing `std::shared_ptr<work>` from `active_` to front of `pending_`) and exits the current turn without decrementing `active_concurrent_` a second time or emitting observer events. Because promotion is monotonic (`concurrent -> exclusive`), each request promotes **at most once**, never loops, and never fails with `queue_full`. Single-threaded executors (`supports_concurrent() == false`) skip rescheduling and run immediately so requests are never dropped.
   - If `reschedule_exclusive` returns `false` (executor stopping or request cancelled), exit silently without invoking the handler (`completion` RAII cleans `inflight_`).
   - Immutable `tool_policy` lives on `registered_tool`. `tool_runtime_state` holds only runtime counters (`active`, `tokens`, `last`, `configured_burst`, `configured_rps`, `clock_started`) protected solely by `policy_mutex_`. `replace_tool` preserves the `std::shared_ptr<detail::tool_runtime_state>` for that tool name without acquiring `policy_mutex_` inside `commit_mutation`; `policy_mutex_` reconciles `(burst, rps, tokens, last)` lazily at admission time (re-initializing/clamping tokens when params change; shrinking `max_concurrency < active` rejects new calls with `-32054` while in-flight calls drain via RAII). `unregister_tool` followed by re-registration creates a fresh `tool_runtime_state`.

### 2.5 Exact `tools/call` admission sequence

1. Look up live snapshot entry (`-32602` if missing; `reschedule_exclusive` only when `supports_concurrent() && scheduled == concurrent && live == exclusive`).
2. Check `op->cancelled || !serving()` **before** `op->timed_out` (client cancel wins before dispatch too); if cancelled/stopping, exit silently. Then check `op->timed_out.load(std::memory_order_acquire)` → skip handler, emit `-32055` (`"deadline_exceeded"`).
3. `policy.allow(name, ctx)`: if `options_.allow_tool != nullptr`, strip `sinks` to `inactive()`, guard re-entrancy via `thread_local` scope, serialize under `allow_mutex_`. Denial or re-entrancy → `-32050` (`"access_denied"`). An exception thrown by `options_.allow_tool` propagates to the worker's `catch (...)` and emits sanitized `-32603` (`"Internal error"`), preserving `v0.6.0` parity (`server.hpp:604`).
4. **Atomic concurrency + dual token-bucket admission (`options_.now()` OUTSIDE lock):**
   - Call `const auto now = options_.now();` **before** locking `policy_mutex_`.
   - Under `policy_mutex_`:
     1. Reconcile `tool_state` bucket config `(configured_burst, configured_rps)` against live `registered_tool::policy.rate_limit` if changed.
     2. Check `max_concurrency` against `tool_state->active`. If `>= max_concurrency` → emit `-32054` (`"concurrency_limit"`), **without burning any rate-limit token**.
     3. Refill global bucket and (if configured) per-tool bucket **only when `now > last_`** (tolerates out-of-order concurrent timestamps across workers without negative drift).
     4. Verify **both** buckets hold `>= 1.0` token before decrementing either. If global lacks a token → `-32051` (`{"reason": "rate_limited", "scope": "global"}`); if tool lacks a token → `-32051` (`{"reason": "rate_limited", "scope": "tool"}`). Neither failure drains the other bucket.
     5. Increment `tool_state->active` and arm an RAII guard holding `std::shared_ptr<detail::tool_runtime_state>` (safe even if the tool is unregistered mid-flight).
5. Validate input schema → invoke handler → validate output schema and run `filter_output`.
6. Pre-`emit()` terminal precedence: if `op->cancelled` → suppress silently (client cancel wins); else if `op->timed_out` → replace reply with `-32055` (`"deadline_exceeded"`). `emit_progress_impl` also suppresses progress notifications when `op->timed_out` is set.
7. Queue rejection: `server::receive()` emits `-32052` (`"queue_full"`) **only** when `executor_->enqueue(...)` returns `sdk_errc::resource_exhausted` (never for `sdk_errc::invalid_state` during shutdown).

### 2.6 Updated admission error registry (`-32050`..`-32055`)

Notifications never produce admission error responses.

| Code | `error.data.reason` | Additional `error.data` | Trigger |
|---|---|---|---|
| `-32050` | `"access_denied"` | — | `allow_tool` rejected (or re-entered) |
| `-32051` | `"rate_limited"` | `"scope": "global" \| "tool"` | Global or per-tool token bucket empty |
| `-32052` | `"queue_full"` | — | Executor `max_pending` full |
| `-32053` | `"subscription_limit"` | — | `resources/subscribe` cap reached |
| `-32054` *(new)* | `"concurrency_limit"` | — | Per-tool `max_concurrency` reached (no token burned) |
| `-32055` *(new)* | `"deadline_exceeded"` | — | Effective deadline elapsed before completion |

---

## 3. Global Lock Ordering

All locks belong to a strict partial order; acquiring a higher or equal level while holding another lock at that level is forbidden:

```text
Level 1: mutation_mutex_
           └─► Level 2: server::mutex_ (snapshot swap / subscription pruning commit only)

Level 2 (mutually independent — NEVER nested, NEVER held across server::mutex_):
         - allow_mutex_        (serializes options_.allow_tool; unused if nullptr)
         - filter_mutex_       (serializes options_.filter_output; unused if nullptr)
         - policy_mutex_       (concurrency counter + global/tool buckets; now() runs BEFORE lock)
         - executor::mutex_    (queue, active counters, reschedule_exclusive, stop flags)
         - deadline_scheduler::mutex_ (min-heap, armed/disarmed flags)

Level 2: server::mutex_
           └─► Level 3: stdio_transport::mutex_ (via transport_send_encoded_ / transport_send_)
```

Hard rules:
- Zero user callbacks (`options_.now`, `allow_tool`, `filter_output`, `observer`, `stop_callback`, handlers) execute while holding any SDK mutex.
- Zero `std::shared_ptr<work>` destructors (whose lambda captures may re-enter `server`) execute while holding `executor::mutex_` or `server::mutex_`.
- `server::wait()` / `wait_for()` snapshot sub-component pointers under `server::mutex_`, release the lock, then join each sub-component outside locks.

---

## 4. Cooperative `detail::deadline_scheduler` (`include/synapse/detail/deadline_scheduler.hpp`)

- Min-heap keyed by `(time_point, seq, std::weak_ptr<deadline_entry>)`.
- **Lazy start:** Zero threads and zero wakeups when no request carries an effective deadline.
- **Idle sleep:** Timer loop compares `remaining = top.deadline - now_fn()`; if positive, clamps `remaining` to a safe ceiling (`std::chrono::hours(24)`) to prevent duration overflow and sleeps via `cv_.wait_for(lock, remaining)` (`0 Hz` idle wakeup).
- **Schedule vs `stop()` safety:** `schedule()` checks `stopping_` under `deadline_scheduler::mutex_` and refuses to lazily spawn the timer thread after `stop()`. If `executor_->enqueue()` fails, `server::receive()` immediately calls `disarm()`.
- **Expiration path:** Sets `entry->timed_out.store(true, std::memory_order_release)`, extracts `std::stop_source`, **releases `deadline_scheduler::mutex_`**, enters `callback_scope(owner)`, then calls `stop_source.request_stop()`.
- **Disarm:** Sets atomic `disarmed` flag on completion/cancellation; heap pops lazily.
- **Shutdown (matches `stop()` / `wait()` invariant):**
  - `stop() noexcept`: sets `stopping_ = true`, swaps heap entries into a local container destroyed outside the lock, calls `cv_.notify_all()` — **never calls `join()`**.
  - `wait()` / `wait_for(timeout)`: rejects self-wait when `timer_id_ == std::this_thread::get_id()` (`sdk_errc::invalid_state`), then joins the timer thread if started.
  - `~deadline_scheduler()`: calls `stop(); (void)wait();`.
- **Deterministic test hook:** Guarded by `#ifdef SYNAPSE_DEADLINE_TEST_HOOKS` (matching `SYNAPSE_STDIO_TRANSPORT_TEST_HOOKS` in `include/synapse/transport.hpp:30-39`), allowing tests to advance a fake atomic clock and invoke `cv_.notify_all()` for deterministic, zero-sleep `-32055` verification under TSan.

---

## 5. Public Observer Hook & Off-Lock `observer_event_batch`

`include/synapse/observer.hpp` defines six pure aggregate event structs (**no raw arguments, secrets, or payloads**) and `class server_observer` with six `virtual ... noexcept` no-op methods:

- `on_request_started(const request_started_event&)`
- `on_request_finished(const request_finished_event&)` (`queue_wait`, `duration`, `error_code`, `is_tool_error`, `cancelled`, `timed_out`)
- `on_notification(const notification_event&)` (`method`, `delivered`)
- `on_admission_rejected(const admission_rejected_event&)` (`method`, `tool_name`, `error_code`, `reason`)
- `on_registry_updated(const registry_updated_event&)` (4 category generations)
- `on_session_closed(const session_closed_event&)` (`close_reason`)

`server_options::observer` uses `std::shared_ptr<server_observer> = nullptr` (eliminates UAF).

**Fast-path & off-lock batching (`include/synapse/detail/server_events.hpp`):**
- `detail::observer_event_batch` lives on the stack, holds `const std::shared_ptr<server_observer>&`, and stores up to 4 value records in an inline `std::array` (falling back to an optional heap vector only if a single critical section emits `> 4` events).
- When `observer == nullptr`, `record(...)` is a single null check: **0 allocations, 0 clock reads, 0 virtual calls**. `server::receive()` reads `admitted_at = options_.now()` **only** when `options_.observer != nullptr || effective_timeout.has_value()`.
- **Exact hook pairing:** `on_request_started` and `on_request_finished` fire **exactly once** in matched 1:1 pairs for every admitted queued request that commits to worker execution (after passing the `reschedule_exclusive` promotion check, so promotions never double-fire). Inline control-plane RPCs (`ping`, `initialize`, `logging/setLevel`) and queued requests cancelled/stop-discarded before entering execution emit neither `started` nor `finished`. `on_session_closed` fires **at most once** (guarded by an atomic `closed_emitted_` flag).
- Inside `server::mutex_` (`emit_notification_locked`, `commit_mutation`, `-32052`, `-32053`, `stop`), code calls only `batch.record(...)`.
- Immediately after releasing **both** `server::mutex_` and `mutation_mutex_` (notably outside `commit_mutation`'s `mutation_mutex_` lock guard), code calls `batch.flush(this)` inside `callback_scope(this)` and `try/catch (...)` (containment of escaping exceptions and rejection of self-wait inside observer hooks, while permitting re-entrant `notify_log()` / `register_tool()` without deadlock).

---

## 6. Benchmarked Optimizations, Differential Oracles & `inflight_` Indexing

Per Constitution §5, every optimization below is gated on the Phase 0 `v0.6.0` (`622a773`) baseline recorded in `docs/verification/v0.7.0-benchmarks.md` and paired with an exact differential oracle test.

| # | Module | `v0.6.0` bottleneck | `v0.7.0` design | Required oracle |
|---|---|---|---|---|
| 1 | `detail/utf8.hpp` + `detail/server_policy.hpp` | `valid_text` filters control chars then allocates & throws via `nlohmann::json(text).dump()` (6–19 `operator new`/op, `1.29 MiB` alloc at `256 KiB` in baseline) | Two `noexcept` `O(N)`/`O(1)` 0-alloc validators: `detail::valid_utf8(sv)` (strict RFC 3629, **allows** C0/DEL control chars including embedded `\x00` for JSON conversion) and `detail::valid_text_utf8(sv)` (**rejects** `< 0x20` except `\t/\n/\r` — including `\x00` — and `0x7F` + RFC 3629, for `server_policy::valid_text`) | `tests/utf8_oracle.cpp`: two independent oracles — `valid_text_utf8` vs verbatim legacy `valid_text` (`server_policy.hpp:88-93`) and `valid_utf8` vs `nlohmann::json(s).dump()` success; all 256 1-byte (incl. `\x00`), all 65,536 2-byte, 3/4-byte boundary cases (overlong, surrogates `D800..DFFF`, `>10FFFF`, truncated), + `100,000` seeded random strings (`0` mismatches) |
| 2 | `detail/schema_validator.hpp` | `representable()` + `dump()` → `std::string` → `jsoncons::json::parse()` | Direct `schema_backend::try_convert(const nlohmann::json&, std::size_t max_depth = 1024)` dispatching on `value_t` (rejecting `value_t::binary` and `discarded`), validating `std::isfinite` and `detail::valid_utf8` on keys/strings in one pass; `max_depth = 1024` matches `jsoncons::json_options::max_nesting_depth` | `tests/json_convert_oracle.cpp`: `exact_jsoncons_equal(a, b)` verifying identical `jsoncons::json_type` (`int64` vs `uint64` vs `double`, distinguishing `1` vs `1.0`), `std::bit_cast<std::uint64_t>` for `double` (`-0.0` vs `+0.0`), byte-exact `std::string_view` including embedded NULs, `value_t::binary` rejection, depth `1024` PASS vs `1025` FAIL, `10,000` seeded random trees, identical `compiled_schema::validate()` verdicts, + Draft 2020-12 **`1,302/1,302`** (`0` skips) |
| 3 | `detail/frame_sink.hpp` + `transport.hpp` + `server.hpp` | Copies `nlohmann::json(reply)` → `frame_fits` (pass 1) → `transport.send` (pass 2) | `detail::frame_sink` implementing `nlohmann::detail::output_adapter_protocol<char>` (vendored `3.11.3`) writing 1 pass into a `std::string` capped at `limit` JSON bytes **excluding** `\n` (`max_encoded_frame_bytes()`), appending trailing `\n` (`limit + 1` total bytes, no copy of `reply.result`, no `std::ostream`); `stdio_transport::send_encoded(std::string&&)` enqueues directly; `if constexpr` fallback keeps `send(const nlohmann::json&)` mock transports working | `tests/frame_sink_oracle.cpp`: byte-exact match against `nlohmann::json(reply).dump() + "\n"`, exact `limit - 1` / `limit` / `limit + 1` boundaries (multi-byte UTF-8 and `\uXXXX` escapes), sanitized fallback (`tool_failure` / `internal_error`), and no allocation beyond `limit + 1` |

### Indexed `inflight_` and executor ID lookup decision

The official 5-repeat Phase 0 baseline on unmodified `622a773` ([v0.7.0-benchmarks.md](../verification/v0.7.0-benchmarks.md), Release `-O2`, GCC `15.2.0`) confirmed linear `O(P)` scaling across `P = 16 / 256 / 1024`:
- `miss_cancel`: `415.52 → 779.75 → 1,981.48 ns` (`4.77×`)
- `enqueue_tail`: `955.84 → 1,712.38 → 5,742.41 ns` (`6.01×`)
- `cancel_tail`: `652.23 → 1,695.31 → 6,213.33 ns` (`9.53×`)

Phase 2A therefore upgrades `server::inflight_` and executor duplicate/cancel lookup to an `O(1)` amortized hash index keyed by normalized `detail::request_id_key` (tag `neg_int` storing raw negative `int64_t` — **never negating `INT64_MIN`**; tag `uint` storing canonical `uint64_t` for non-negative `int64_t` and `uint64_t`; tag `string` storing `std::string`; `nullptr` rejected) — preserving exact `same_request_id` (`std::cmp_equal`) semantics while keeping `10^5` req TSan stress well under timeout.

---

## 7. Upstream `jsoncons` Qualification Audit (`ADR-004`)

Verified via GitHub API on 2027-01-01:
- **Latest official tagged release:** **`v1.10.0`** (`2026-10-05T17:54:16Z`); no `v1.11+` tag exists.
- **Unreleased `master` (`0bbb3fc4a0`, `2027-01-01`):** introduces internal `jsonschema` refactors (`schema_registry`, `document_schema`, PR #856 `unevaluatedItems`, recursion detection `6ddf24e920`, email validation `611b8710ae`), but no tagged release removes the 7-file `ADR-004` patch surface (embedded NUL ranges, query-bearing `$id`/dialect resolution, fragment-entry dynamic anchors, and `SRELL` Unicode property escapes).
- **Decision:** Retain pinned **`jsoncons v1.10.0`** + 7-file `ADR-004` patch + **`SRELL 2026.07`**. Do not chase untagged `master`. Re-audit when a tagged `jsoncons >= v1.11.0` release ships.

---

## 8. Modular Decomposition & Shift-Left Fuzzing

| Header | Role | Notes |
|---|---|---|
| `include/synapse/executor.hpp` *(new)* | Public `tool_concurrency`, `execution_request`, `executor`, `manual_executor`, `thread_pool_executor` | Included via `mcp.hpp` and `server_options.hpp` |
| `include/synapse/observer.hpp` *(new)* | Public 6 event aggregates + `server_observer` | Included via `mcp.hpp` and `server_options.hpp` |
| `include/synapse/detail/server_events.hpp` *(new, ~110L)* | `operation` (`id`, `cancelled`, `timed_out`, `admitted_at`), `callback_scope`, `observer_event_batch`, `request_id_key` | Extracted from `server.hpp` |
| `include/synapse/detail/server_subscriptions.hpp` *(new, ~120L)* | `handle_resources_subscribe_atomic`, `handle_resources_unsubscribe_atomic`, off-lock pruning helpers | Extracted from `server.hpp` |
| `include/synapse/detail/{manual_executor,thread_pool_executor,deadline_scheduler}.hpp` *(new)* | Bounded execution adapters and lazy deadline min-heap | `stop()` never joins |
| `include/synapse/detail/{utf8,frame_sink}.hpp` *(new)* | Zero-alloc UTF-8 validators and single-pass `output_adapter_protocol` sink | Phase 2B |
| `include/synapse/server.hpp` *(refactored)* | Lifecycle, protocol routing, executor/deadline/observer wiring, `inflight_` index | Hard cap **`< 800` lines** (`~600–680` target) |

**Fuzz Target #7 (`fuzz_utf8_and_json_convert`):** `tests/fuzz/fuzz_utf8_and_json_convert.cpp` + `>= 24` corpus seeds exercising `detail::valid_utf8`, `detail::valid_text_utf8`, and `schema_backend::try_convert` (embedded NULs, invalid surrogates, non-finite floats, nesting depth `1024`/`1025`). CI expands from `6 -> 7` targets (`7 x 30s` PR smoke, `7 x 600s` nightly), and `clang-tidy-19` covers `examples/manual_loop_server.cpp` and `fuzz_utf8_and_json_convert.cpp`.

---

## 9. Era Mapping (`2025-11-25` Stateful → `2026-07-28` Stateless in `v0.9.0`)

Per Roadmap invariant #6:

| `v0.7.0` feature | `2025-11-25` stateful behavior | `2026-07-28` stateless mapping (`v0.9.0` / `ADR-010`) |
|---|---|---|
| **`executor` (`owned`, `manual`, `thread_pool`)** | Dispatches admitted session requests; `exclusive`/`concurrent` FIFO barrier | **Carries over unchanged (transport- & era-agnostic):** stateless requests and `tasks` steps (`tasks/get`, `tasks/update`) dispatch directly onto the same `synapse::executor` seam |
| **Per-tool `tool_policy` (`max_concurrency`, `rate_limit`, `deadline`)** | Process-local atomic concurrency cap + dual token buckets; admit-anchored cooperative deadline | **Carries over unchanged:** local resource protection and per-request SLA deadlines apply identically per incoming self-describing request (and per task step in `tasks`); stateless mode adds no per-session quota state |
| **`server_observer` & `observer_event_batch`** | Emits sanitized lifecycle/RPC/admission/registry events off-lock | **Carries over unchanged:** `on_session_closed` fires on transport close/shutdown; per-request hooks cover `server/discover` and stateless RPCs identically |
| **`detail::utf8`, `try_convert`, `detail::frame_sink`** | Pure encoding/validation hot paths | **Carries over unchanged:** directly reused by the `v0.8.0` `synapse::transport` concept and `v0.9.0` `_meta` validation |

---

## 10. Exit Gate Criteria

1. Reproducible before/after `synapse_bench` (`Release -O2`, 5 repeats) in `docs/verification/v0.7.0-benchmarks.md` covering Bench 1–4, 5a (`inflight_` `P=16/256/1024`), and 5b (`1/4/8` workers, `observer` null vs no-op, `allow_tool` null vs `allow_mutex_`).
2. `tests/executors.cpp`: `manual_executor` (pump, unpumped `~server()`, self-wait), `thread_pool_executor` (FIFO `exclusive` barrier, starvation resistance, `stop()` from worker without `std::terminate`, double-bind/invalid-options reject, `replace_tool` `concurrent <-> exclusive` + `unregister_tool` while queued), plus `examples/manual_loop_server` running end-to-end over stdio pipes.
3. `tests/tool_policies.cpp`: `-32050`/`-32051` (`scope`)/`-32054` (no token burned)/`-32055` (deterministic via `SYNAPSE_DEADLINE_TEST_HOOKS`, zero real sleep), client cancel beats deadline, `options_.now()` outside `policy_mutex_`, RAII safety on mid-flight `unregister_tool`.
4. `tests/observer.cpp`: all 6 hooks off-lock, `observer == nullptr` zero-alloc/zero-clock fast path, exception containment, self-wait rejection, re-entrant `notify_log`/`register_tool` deadlock-free.
5. Differential oracles (`utf8_oracle`, `json_convert_oracle`, `frame_sink_oracle`) 100% pass, Draft 2020-12 `1,302/1,302` (`0` skips), `7/7` fuzz replay targets.
6. `tests/tsan_stress_v070.cpp`: `thread_pool_executor(8)`, `100,000` requests, `10%` cancellation, deadlines, dynamic registry swaps, notifications, observer; exact accounting, `0` `exclusive` overlap, `0` TSan races (`CTest TIMEOUT 120`).
7. `include/synapse/server.hpp < 800` lines, `0` warnings across Debug/Release/ASan+UBSan/TSan (GCC 14/15, Clang 19, MSVC `/W4`), `clang-tidy-19 --warnings-as-errors=*`, relocatable `find_package(synapse_mcp 0.7.0)` (rejects `0.6.0`/`0.8.0`), offline `:ro` (`unshare -r -m -n`) + 4/4 tamper controls, deterministic SBOM `0.7.0`, SkillSpector `PE5 = 0`, multi-host interop, and green Hosted CI (`6/6` jobs) before marking `ROADMAP.md` `Done`.

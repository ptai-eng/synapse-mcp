# ADR-007: Server notifications, dynamic registry snapshot-swap, subscriptions, and 2026-07-28 era mapping

- Status: Accepted and implemented in `v0.6.0` (`ea1b370`, [CI run 52277180991](https://github.com/ptai-eng/synapse-mcp/actions/runs/52277180991))
- Date: 2026-12-27
- Applies to: Synapse MCP v0.6.0 and subsequent `0.x` releases until superseded
- Supersedes: Frozen-registry-after-`start()` clause and strict worker-only `filter_output` thread clause of [ADR-002](0002-runtime-ownership.md) (and [ADR-006](0006-rich-static-surface.md) hard invariant #1); all other invariants of `ADR-001` through `ADR-006` remain in force
- Related: [ADR-001](0001-product-and-protocol.md), [ADR-002](0002-runtime-ownership.md), [ADR-003](0003-schema-validation.md), [ADR-004](0004-schema-qualification-corrections.md), [ADR-005](0005-packaging-platforms-security-policy.md), [ADR-006](0006-rich-static-surface.md), [constitution](../../.specify/memory/constitution.md), [ROADMAP](../../ROADMAP.md)

## Context

`v0.5.0` ([ADR-006](0006-rich-static-surface.md)) completed the static MCP `2025-11-25` data and discovery surface while keeping registration frozen after `start()` ([ADR-002](0002-runtime-ownership.md)) and leaving the `request_context` v2 `sinks` handle inactive. Native applications exposing live tools, evolving document catalogs, long-running operations, and structured diagnostic logs require:

1. Server-to-client notifications (`notifications/progress`, `notifications/message`, `notifications/{tools,resources,prompts}/list_changed`, `notifications/resources/updated`).
2. Control-plane and resource-plane session methods (`logging/setLevel`, `resources/subscribe`, `resources/unsubscribe`).
3. Thread-safe, atomic dynamic registry mutation while serving, paired with generation-checked pagination cursors so stale traversals fail deterministically instead of skipping or duplicating items.

Per [Constitution §4](../../.specify/memory/constitution.md) (*"The initial server profile freezes registration before serving. Dynamic registration and concurrent registry mutation require a separate design and tests"*) and Governance (*"Record product-scope or protocol changes in a new ADR that supersedes the old decision; do not silently reinterpret accepted decisions"*), this ADR formally supersedes two narrow clauses of `ADR-002` — the frozen-registry-after-`start()` rule and the worker-only execution-thread clause for `options_.filter_output` (extended to serialized synchronous execution on out-of-band `server::notify_log` callers inside `callback_scope`) — and defines the concurrency, wire-protocol, security, and era-mapping contracts for `v0.6.0`.

## Decision

### Preserved hard invariants

1. **Ownership and single-worker execution (`ADR-002`, with narrow `filter_output` serialization amendment):** `synapse::server` continues to borrow its transport, execute all application handlers and `options_.allow_tool` exclusively on its single owned worker (`detail::owned_executor`), reject self-waiting from SDK callbacks (`callback_scope`), provide thread-safe nonblocking `stop() noexcept`, and never detach threads, forcibly terminate non-cooperative callbacks, or allow exceptions to escape SDK-owned threads. As an explicit narrow amendment to `ADR-002`, `options_.filter_output` remains serialized across threads (never invoked concurrently) via `policy_.filter_mutex_`, executing on the worker for RPCs / `ctx.report_progress` / `ctx.log` and synchronously on the calling thread inside `callback_scope(this)` for out-of-band `server::notify_log(...)` (§2.3).
2. **Header-only C++23 core and zero new third-party dependencies (`Constitution §2`, `ADR-003`–`ADR-006`):** `synapse::mcp` keeps the exact pinned dependency set (`nlohmann/json` 3.11.3, patched `jsoncons` v1.10.0, `SRELL` 2026.07). Immutable snapshots, batch staging, RFC 5424 log codecs, subscription tracking, and notification encoding live in standard C++23.
3. **Pure aggregate public structs and `request_context` v2 layout preservation (`ADR-006`):** Every public option, descriptor, and result struct remains a C++23 aggregate (`std::is_aggregate_v<T> == true`) supporting designated initializers. `request_context` keeps its exact five data members and layout locked in `v0.5.0`; handler signatures do not break.
4. **Truthful capability advertisement (`Constitution §3`):** Capabilities are advertised in `initialize` if and only if their declared behavior is enabled and implemented.
5. **Deep-module decomposition (`< 800` lines in `server.hpp`):** Registry staging/snapshot logic and notification parsing/encoding move into focused internal headers under `include/synapse/detail/`, keeping [server.hpp](../../include/synapse/server.hpp) under `800` lines and sharing pure parser seams directly with unit tests and fuzz harnesses.

---

## 1. Public C++23 API Contract

### 1.1 `server_options` additions (`include/synapse/server_options.hpp`)

Seven defaulted fields append to `synapse::server_options` (preserving `std::is_aggregate_v<server_options>` and existing designated initializers):

```cpp
struct server_options {
    // Existing v0.3.0–v0.5.0 fields (unchanged)
    std::size_t max_pending_requests = 16;
    std::size_t tool_burst = 16;
    double tool_requests_per_second = 16.0;
    std::function<bool(std::string_view, const request_context&)> allow_tool = nullptr;
    std::function<std::expected<std::string, handler_error>(
        std::string_view, std::string_view, const request_context&)> filter_output = nullptr;
    std::function<std::chrono::steady_clock::time_point()> now = [] {
        return std::chrono::steady_clock::now();
    };
    std::optional<std::string> instructions = std::nullopt;
    std::optional<std::size_t> list_page_size = std::nullopt;
    std::size_t max_binary_content_bytes = 524'288;
    std::size_t max_icon_data_bytes = 65'536;

    // v0.6.0 Server Notifications & Dynamic Capabilities (explicit opt-in)
    bool enable_tools_list_changed = false;
    bool enable_resources_list_changed = false;
    bool enable_prompts_list_changed = false;
    bool enable_resource_subscriptions = false;
    bool enable_logging = false;
    log_level default_log_level = log_level::info;
    std::size_t max_resource_subscriptions = 256;
};
```

- **Opt-in defaults:** All five capability flags default to `false`. Existing static servers keep identical `InitializeResult.capabilities` objects (`capabilities["resources"] == {}`, `capabilities["prompts"]` omitting `"listChanged"`, `capabilities["logging"]` omitted, `resources/subscribe` returning `-32601`) with zero behavioral drift.
- **Limit validation at `start()`:** Following `ADR-002` (*"Reject zero/invalid limits locally with `sdk_error`; do not silently disable protection"*), `start()` fails with `sdk_errc::invalid_state` (transitioning to `stopped`) if `max_resource_subscriptions == 0` or if `default_log_level` is outside the valid RFC 5424 range `[log_level::debug, log_level::emergency]`.
- **Default `server_info::version`:** Updated in [protocol.hpp](../../include/synapse/protocol.hpp) from `"0.5.0"` to `"0.6.0"`.

| Trade-off: capability flags | Rationale | Outcome |
|---|---|---|
| Per-category opt-in booleans (`enable_*_list_changed`, `enable_resource_subscriptions`, `enable_logging`), defaulting `false` | Matches MCP `2025-11-25` per-capability granularity; preserves exact v0.3–v0.5 static capabilities and `-32601` guards; upholds Constitution §3 | Accepted |
| Enable all dynamic/logging/subscribe flags by default | Breaks existing static servers that advertise empty capability objects and reject `resources/subscribe` / `logging/setLevel`; advertises capabilities an embedding app may never emit | Rejected |
| Add timer-based trailing-edge progress throttling (`min_progress_interval`) | Requires background flush timers or silently drops final `progress == total` updates; contradicts single-worker ownership; callers already control cadence | Rejected |

### 1.2 Exact `initialize` capability advertisement

`initialize` reads an immutable `registry_snapshot` and emits `InitializeResult.capabilities` strictly according to Constitution §3 and MCP `2025-11-25`:

| Capability key | Condition for presence | Emitted JSON object |
|---|---|---|
| `"tools"` | `!snap->tools.empty() \|\| options_.enable_tools_list_changed` | `{"listChanged": true}` if `enable_tools_list_changed`; otherwise `{}` |
| `"resources"` | `!snap->resources.empty() \|\| !snap->resource_templates.empty() \|\| options_.enable_resources_list_changed \|\| options_.enable_resource_subscriptions` | Object containing `"subscribe": true` iff `enable_resource_subscriptions` and `"listChanged": true` iff `enable_resources_list_changed` (`{}` if neither) |
| `"prompts"` | `!snap->prompts.empty() \|\| options_.enable_prompts_list_changed` | `{"listChanged": true}` if `enable_prompts_list_changed`; otherwise `{}` |
| `"logging"` | `options_.enable_logging` | `{}` |
| `"completions"` | `snap->has_completions()` | `{}` |

**Dynamic `completions` gating:** MCP `2025-11-25` defines `completions?: {}` with no `listChanged` sub-field. `initialize` advertises `"completions": {}` iff `snap->has_completions()` at handshake time, and `handle_completion` always gates dynamically on the current snapshot's `snap->has_completions()` (matching `ADR-006 §6`):

- Initial/fallback completer registered before `initialize` and at least one completer remains active → `"completions": {}` advertised and `completion/complete` dispatches normally (returning `{completion: {values: []}}` for valid prompt/template refs that have no target-specific or fallback handler).
- All completers dynamically unregistered after `initialize` → `snap->has_completions()` becomes `false` and `completion/complete` returns `-32601 Method not found`.
- Completer dynamically added after an empty-completions `initialize` → `"completions"` was not advertised at handshake (clients respecting `initialize` will not call it), though a direct `completion/complete` request executes against the current snapshot (`snap->has_completions() == true`). Servers planning dynamic completions should register an initial or fallback completer before `start()`.

### 1.3 Dynamic mutation methods and atomic batching (`synapse::server`, `synapse::registry_batch`)

All registration, replacement, unregistration, and batch-update methods return `std::expected<void, sdk_error>` and obey one uniform lifecycle and atomicity contract:

- **Allowed lifecycle states:** `configuring`, `starting`, and `running`.
- **Rejected lifecycle states:** `stopping` and `stopped` fail with `sdk_errc::invalid_state` without mutating state.
- **Independent of `listChanged` opt-in:** Dynamic mutation is permitted regardless of whether `enable_*_list_changed` is `true` or `false`. When `enable_*_list_changed == false`, mutations still update the snapshot and advance pagination generation while suppressing `notifications/*/list_changed` emission (Constitution §3: unadvertised notifications are never sent).
- **Strong exception / rollback guarantee:** Descriptor validation, Draft 2020-12 schema compilation (`inputSchema` and `outputSchema`), and RFC 6570 URI template compilation run on a staged snapshot **before** swapping the active snapshot. Any validation, schema, missing-target, or duplicate-target failure leaves the active snapshot, generations, subscriptions, and wire stream completely unchanged.

#### Single-item mutation methods on `synapse::server`

| Category | Methods (`-> std::expected<void, sdk_error>`) | Key error semantics |
|---|---|---|
| **Tools** | `register_tool(tool, tool_handler)`<br>`register_tool(tool, tool_handler, const schema_catalog&)`<br>`replace_tool(tool, tool_handler)`<br>`replace_tool(tool, tool_handler, const schema_catalog&)`<br>`unregister_tool(std::string_view name)` | `register_tool`: `invalid_schema` on invalid descriptor/schema or duplicate name.<br>`replace_tool`: `invalid_state` if name absent; `invalid_schema` on invalid descriptor/schema.<br>`unregister_tool`: `invalid_state` if name absent. |
| **Resources** | `register_resource(resource, resource_handler)`<br>`replace_resource(resource, resource_handler)`<br>`unregister_resource(std::string_view uri)` | `invalid_state` on invalid descriptor, duplicate URI (`register`), or missing URI (`replace`/`unregister`). `unregister_resource` prunes orphaned subscriptions (§5.4). |
| **Resource templates** | `register_resource_template(resource_template, resource_template_handler)`<br>`replace_resource_template(resource_template, resource_template_handler)`<br>`unregister_resource_template(std::string_view uri_template)` | `register_resource_template`: `invalid_schema` on invalid descriptor/template or duplicate `uriTemplate`.<br>`replace_resource_template`: preserves registration-order match slot (`ADR-006 §5`); `invalid_state` if absent, `invalid_schema` if invalid.<br>`unregister_resource_template`: `invalid_state` if absent; cascades removal of bound `template_completions_` and prunes orphaned subscriptions. |
| **Prompts** | `register_prompt(prompt, prompt_handler)`<br>`replace_prompt(prompt, prompt_handler)`<br>`unregister_prompt(std::string_view name)` | `invalid_state` on invalid descriptor, duplicate name (`register`), or missing name (`replace`/`unregister`). `unregister_prompt` cascades removal of bound `prompt_completions_`. |
| **Completions** | `register_prompt_completion(std::string prompt_name, completion_handler)`<br>`replace_prompt_completion(std::string prompt_name, completion_handler)`<br>`unregister_prompt_completion(std::string_view prompt_name)`<br>`register_resource_template_completion(std::string uri_template, completion_handler)`<br>`replace_resource_template_completion(std::string uri_template, completion_handler)`<br>`unregister_resource_template_completion(std::string_view uri_template)`<br>`register_completion(completion_handler)`<br>`replace_completion(completion_handler)`<br>`unregister_completion()` | `invalid_state` on null handler, missing prompt/template target, duplicate registration (`register_*`), or missing completer (`replace_*`/`unregister_*`). Preserved across `replace_prompt` / `replace_resource_template`. |

#### Atomic batch update (`synapse::registry_batch` + `server::update_registry`)

`synapse::registry_batch` (defined in `include/synapse/detail/registry.hpp`, re-exported in `namespace synapse` via `<synapse/server.hpp>`) is a value-based ordered operation queue built completely **outside** any server lock:

```cpp
class registry_batch {
public:
    registry_batch& register_tool(tool descriptor, tool_handler handler,
                                  schema_catalog catalog = {});
    registry_batch& replace_tool(tool descriptor, tool_handler handler,
                                 schema_catalog catalog = {});
    registry_batch& unregister_tool(std::string name);

    registry_batch& register_resource(resource descriptor, resource_handler handler);
    registry_batch& replace_resource(resource descriptor, resource_handler handler);
    registry_batch& unregister_resource(std::string uri);

    registry_batch& register_resource_template(resource_template descriptor,
                                               resource_template_handler handler);
    registry_batch& replace_resource_template(resource_template descriptor,
                                              resource_template_handler handler);
    registry_batch& unregister_resource_template(std::string uri_template);

    registry_batch& register_prompt(prompt descriptor, prompt_handler handler);
    registry_batch& replace_prompt(prompt descriptor, prompt_handler handler);
    registry_batch& unregister_prompt(std::string name);

    registry_batch& register_prompt_completion(std::string prompt_name,
                                               completion_handler handler);
    registry_batch& replace_prompt_completion(std::string prompt_name,
                                              completion_handler handler);
    registry_batch& unregister_prompt_completion(std::string prompt_name);

    registry_batch& register_resource_template_completion(std::string uri_template,
                                                          completion_handler handler);
    registry_batch& replace_resource_template_completion(std::string uri_template,
                                                         completion_handler handler);
    registry_batch& unregister_resource_template_completion(std::string uri_template);

    registry_batch& register_completion(completion_handler handler);
    registry_batch& replace_completion(completion_handler handler);
    registry_batch& unregister_completion();

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
};

// On synapse::server:
std::expected<void, sdk_error> update_registry(registry_batch batch);
```

- Operations execute sequentially against one staged copy of the current snapshot, so ordering dependencies work naturally within one atomic commit (e.g., `register_prompt("p", ...)` followed by `register_prompt_completion("p", ...)`, or `unregister_tool("t")` followed by `register_tool("t", ...)`).
- An empty `registry_batch` is a valid no-op returning `{}` with zero generation increment and zero notifications (still rejected in `stopping`/`stopped` with `sdk_errc::invalid_state`).
- Because `registry_batch` is pure data, `update_registry` never invokes arbitrary user code while holding `mutation_mutex_` or `server::mutex_`, eliminating callback-induced mutation deadlocks.

| Trade-off: batch API shape | Rationale | Outcome |
|---|---|---|
| Value-based ordered `registry_batch` passed to `update_registry(registry_batch)` | Preserves operation order; zero user callback under server locks; single shared staging engine for single-item and batch methods | Accepted |
| Callback-based `update_registry(Fn&&)` running user lambda under `mutation_mutex_` | User lambda calling `server::register_*` or `server::stop()` could deadlock or invert locks | Rejected |
| Unordered aggregate of separate `add_*`/`remove_*` vectors | Ambiguous ordering when replacing/removing-then-adding the same key or adding a prompt plus its completion in one batch | Rejected |

### 1.4 Out-of-band server notification helpers on `synapse::server`

```cpp
[[nodiscard]] bool notify_log(log_level level, std::string_view logger,
                              const nlohmann::json& data) noexcept;
[[nodiscard]] bool notify_log(log_level level,
                              const nlohmann::json& data) noexcept;
[[nodiscard]] bool notify_resource_updated(std::string_view uri) noexcept;
```

- All three methods are `noexcept`, thread-safe, and safe to invoke from external application threads or re-entrantly from inside any handler callback on the application worker.
- Return `true` if and only if the notification passed capability, lifecycle, threshold/subscription, policy, and frame-size checks and was admitted to `transport_send_`; return `false` otherwise without throwing or stopping the server.

### 1.5 `request_context` v2 sink activation (`include/synapse/handlers.hpp`)

To preserve Constitution §3 when `notifications/progress` is active while `options_.enable_logging == false`, `detail::request_sinks` adds two `const noexcept` capability queries while leaving `request_context`'s five data members, size, alignment, and `std::is_aggregate_v<request_context>` completely unchanged:

```cpp
struct request_sinks {
    virtual ~request_sinks() = default;
    [[nodiscard]] virtual bool can_emit_progress() const noexcept { return false; }
    [[nodiscard]] virtual bool can_emit_log() const noexcept { return false; }
    virtual bool emit_progress(const progress_token&, double,
                               std::optional<double>, std::string_view) const noexcept {
        return false;
    }
    virtual bool emit_log(log_level, std::string_view,
                          const nlohmann::json&) const noexcept {
        return false;
    }
};
```

`request_context::can_report_progress()` returns `progress.has_value() && sinks.active() && sinks.get()->can_emit_progress()`. `request_context::can_log()` returns `sinks.active() && sinks.get()->can_emit_log()`. An unbound `request_context` (`sinks.active() == false`) continues to return `false` for all sink queries and emitters.

Exact `bound_request_sinks` predicates:

- `can_emit_progress()` returns `true` iff `!policy_.in_filter_scope() && !op->cancelled && serving() && protocol_ == connection::ready` (checking `op->cancelled`, `serving()`, and `protocol_` under `server::mutex_`).
- `can_emit_log()` returns `true` iff `options_.enable_logging && !policy_.in_filter_scope() && serving() && protocol_ == connection::ready`.
- **Cancellation distinction:** `ctx.report_progress(...)` is suppressed as soon as `op->cancelled` is set, whereas `ctx.log(...)` remains permitted during graceful cooperative-cancellation cleanup as long as `options_.enable_logging && serving() && protocol_ == connection::ready` (session-level diagnostic logs cease immediately once `stop()` leaves `serving()` / `ready`).

---

## 2. Concurrency, Snapshot-Swap Model, and Lock Hierarchy

### 2.1 Immutable `detail::registry_snapshot`

`include/synapse/detail/registry.hpp` holds all registry state in an immutable `registry_snapshot`:

- Every entry is wrapped in `std::shared_ptr<const registered_*>` (`registered_tool` holds `std::shared_ptr<const detail::compiled_schema>` for `validator` and optional `output_validator`; `registered_resource_template` holds `std::shared_ptr<const detail::compiled_uri_template>`).
- Maps use transparent `std::less<>` (`std::map<std::string, ..., std::less<>>`) for zero-allocation `std::string_view` lookups.
- `resource_templates` retains insertion order in a `std::vector<std::shared_ptr<const registered_resource_template>>` for `resources/read` first-match priority (`ADR-006 §5`), paired with `std::map<std::string, std::size_t, std::less<>> resource_template_index` for $O(\log N)$ lookup and lexicographic `resources/templates/list` ordering. `replace_resource_template` overwrites its existing vector slot in place; `unregister_resource_template` erases the slot and re-indexes remaining entries.
- **Copy-on-write without recompilation:** Staging a mutation shallow-copies the map/vector of `std::shared_ptr<const ...>` pointers ($O(K)$ pointer refcount copies). Unchanged tools and templates are never recompiled or deep-copied.

### 2.2 Server-mutex-free atomic snapshot loads and publication

`synapse::server` stores the active snapshot in:

```cpp
std::atomic<std::shared_ptr<const detail::registry_snapshot>> snapshot_;
```

Per Constitution §5, note that standard-library `std::atomic<std::shared_ptr<T>>` (`libstdc++` and MSVC STL) has `is_always_lock_free == false` (it uses an internal short-lived library micro-spinlock rather than hardware wait-free atomics). It is still **server-mutex-free** — eliminating any acquisition of `server::mutex_` or `mutation_mutex_` on hot read/dispatch paths — and passes ThreadSanitizer cleanly (verified empirically on local `g++ 15.2.0` `-fsanitize=thread`).

- **Worker / reader path (server-mutex-free):** At the entry of `application(req, bound_context)` on the worker thread, the server executes `auto snap = snapshot_.load(std::memory_order_acquire);` without acquiring `server::mutex_` or `mutation_mutex_`. That single `snap` governs lookup, validation, handler execution, output validation, and pagination for the entire request, keeping every referenced descriptor, handler, compiled schema, and compiled template alive even if concurrent mutations swap in a newer snapshot mid-flight.
- **Mutator path (`update_registry` / single-item wrappers, zero template matching under `server::mutex_`):**
  1. Acquire `mutation_mutex_` (serializes concurrent writers; never acquired by reader/worker during dispatch).
  2. Check lifecycle state under a brief `server::mutex_` load (fast-fail `stopping`/`stopped` before compiling schemas).
  3. Clone `*snapshot_.load(std::memory_order_acquire)` into a local mutable staging snapshot and apply all operations (compiling schemas/templates completely outside `server::mutex_`).
  4. On any validation/schema error, discard staging snapshot, release `mutation_mutex_`, and return `sdk_error`.
  5. **Off-lock subscription pruning preparation (only if resources or resource templates were removed):**
     - Track a monotonic `std::uint64_t subscriptions_version_` under `server::mutex_` (incremented on every insert into `subscriptions_`).
     - Acquire `server::mutex_` briefly to snapshot `sub_ver = subscriptions_version_` and copy current `subscriptions_` URIs into a local vector; release `server::mutex_`.
     - **Outside `server::mutex_`**, evaluate `staged->matches_resource_uri(uri)` for every uncached URI, caching results in a local `evaluated` map and recording unmatched URIs in `dead_uris` (so no URI is matched more than once even on retry).
  6. **Atomic commit under `server::mutex_`:**
     - Acquire `server::mutex_`.
     - Re-check `state_ != lifecycle::stopping && state_ != lifecycle::stopped` (closes TOCTOU race with concurrent `stop()`).
     - If step 5 ran and `subscriptions_version_ != sub_ver` (a concurrent `resources/subscribe` inserted a URI during step 5), copy only the delta URIs not yet in `evaluated`, refresh `sub_ver = subscriptions_version_`, release `server::mutex_`, evaluate the delta against `staged` off-lock, and re-acquire `server::mutex_` (bounded because `subscriptions_.size() <= max_resource_subscriptions` and `evaluated` monotonically covers them).
     - If `state_ == lifecycle::starting || state_ == lifecycle::running`, increment per-list generation counters (§3) for each mutated list category; if `state_ == lifecycle::configuring`, keep all generations at `0`.
     - Atomically publish `auto old_snap = snapshot_.exchange(std::move(staged), std::memory_order_acq_rel);`.
     - Erase each URI in `dead_uris` from `subscriptions_` ($O(|dead| \log S)$, zero RFC 6570 matching under `server::mutex_`).
     - If `protocol_ == connection::ready && serving()`, emit `notifications/<category>/list_changed` for each mutated category whose `enable_<category>_list_changed` flag is `true` (deterministic order: `tools`, `resources`, `prompts`).
  7. Release `server::mutex_` and `mutation_mutex_`.
  8. **Deferred destruction outside all locks:** `old_snap` is destroyed *after* releasing both `server::mutex_` and `mutation_mutex_`, so destructors of captured user state inside unregistered/replaced handlers never run while holding any SDK lock (matching `owned_executor.hpp`).

### 2.3 Strict lock hierarchy, `callback_scope`, and re-entrancy safety

To guarantee deadlock freedom across external threads, reader thread, worker thread, handler callbacks, and `filter_output` callbacks, all mutexes follow a strict total order (a thread holding level $L$ may only acquire levels $> L$):

```mermaid
flowchart LR
    L1["Level 1: policy_.filter_mutex_\n(serializes user filter_output)"] --> L2["Level 2: server::mutation_mutex_\n(serializes registry commits)"]
    L2 --> L3["Level 3: server::mutex_\n(lifecycle, protocol, inflight,\nsubscriptions, log_level, wire admission)"]
    L3 --> L4["Level 4: transport internal mutex\n(bounded outbound queue)"]
```

- **Zero locks during handlers and `allow_tool`:** Application handlers and `options_.allow_tool` execute on the worker holding no server mutexes. Calling `register_*`, `replace_*`, `unregister_*`, `update_registry`, `ctx.report_progress`, `ctx.log`, `notify_log`, `notify_resource_updated`, or `stop()` from inside any handler callback cannot deadlock.
- **`callback_scope` on external `notify_log` (prevents `wait()` deadlock):** `server::notify_log(...)` enters `callback_scope scope(this);` before invoking `policy_.filter(...)`. If a user's `filter_output` hook attempts to call `server.wait()` or `server.wait_for()` from an external `notify_log` thread while holding `filter_mutex_`, `callback_scope::contains(this)` is `true` and `wait()`/`wait_for()` immediately rejects with `sdk_errc::invalid_state` instead of deadlocking permanently against the application worker.
- **Centralized `filter_output` serialization, RPC+notification `sinks` stripping, and `filter_scope` anti-recursion:**
  - `detail::server_policy::filter(...)` serializes all `options_.filter_output` calls (from worker RPCs, `ctx.report_progress`, `ctx.log`, and external `server::notify_log`) under `filter_mutex_` (Level 1) so user `filter_output` hooks never experience unsynchronized concurrent invocations.
  - Inside `detail::server_policy::filter(...)`, **before** invoking `options_.filter_output`, a local copy `request_context filter_ctx = context; filter_ctx.sinks = detail::request_sink_handle::inactive();` is constructed. This centrally strips active `sinks` for **every** path — all RPC paths (`handle_tools_call`, `handle_prompts_get`, `handle_resources_read`, `handle_completion`, `content_codec.hpp`) as well as notifications (`emit_progress`, `emit_log`, `notify_log`; for out-of-band `notify_log`, `id = nullptr`, default `stop_token`, `sinks = inactive`).
  - A `thread_local` linked-list `filter_scope` (same pattern as `callback_scope`) is entered inside `server_policy::filter(...)` around `options_.filter_output`. Both `can_emit_progress()` / `can_emit_log()` and the **entry** of `emit_progress`, `emit_log`, and `notify_log` check `policy_.in_filter_scope()` immediately — suppressing any re-entrant call (even via a captured `server&`, with empty `message`, or when `filter_output` is bypassed on a branch) before acquiring `filter_mutex_` or emitting wire frames.
  - Because `mutation_mutex_` and `server::mutex_` never call `filter_output`, even a `filter_output` hook calling `update_registry` or `stop()` strictly obeys Level 1 → Level 2 → Level 3.
- **Executor lock independence (`ADR-002` preserved):** `executor_->enqueue()`, `cancel()`, `stop()`, `wait()`, and `wait_for()` are never called while holding `server::mutex_` or `mutation_mutex_`.

---

## 3. Generation-Tagged Pagination Cursors

[include/synapse/detail/pagination.hpp](../../include/synapse/detail/pagination.hpp) already reserves bytes `4..11` (`generation_be64`) inside the 24-byte CRC32-protected Base64URL cursor (`magic='SC'`, `version=1`, `method_tag`, `generation_be64`, `offset_be64`, `crc32_be32`). `v0.6.0` activates `generation_be64` with zero wire-format change.

### Per-list-method generation semantics

`registry_snapshot` tracks four independent `std::uint64_t` generation counters matching the four `detail::list_method` tags:

1. `tools_generation` (`list_method::tools`)
2. `resources_generation` (`list_method::resources`)
3. `resource_templates_generation` (`list_method::resource_templates`)
4. `prompts_generation` (`list_method::prompts`)

| Rule | Behavior |
|---|---|
| **Boot / `configuring` phase** | All four counters start at `0`. Mutations performed while `state_ == lifecycle::configuring` keep all generations at `0` (100% compatible with existing `v0.5.0` static pagination tests asserting `generation == 0`). |
| **Post-`start()` dynamic mutations** | Each committed single-item mutation or `update_registry(batch)` during `starting` or `running` increments the generation by `+1` **only** for the list categories modified in that commit (a batch modifying 10 tools increments `tools_generation` once; completion-only mutations increment zero list generations). |
| **Stale cursor rejection** | `list_page` passes the current snapshot's category generation to `detail::paginate_static(items.size(), options_.list_page_size, cursor, method, generation)`. Any cursor whose `generation_be64 != current_generation` fails `decode_cursor` and returns JSON-RPC `-32602 Invalid params` (`"Invalid pagination cursor"`), signaling the client to restart pagination from page 1. |
| **Cross-category isolation** | Mutating a tool invalidates active `tools/list` cursors (`-32602`) while leaving in-flight `resources/list`, `resources/templates/list`, and `prompts/list` cursors valid. Mutating a static resource does not invalidate `resources/templates/list` cursors, and vice versa. |
| **Interaction with `list_page_size`** | When `options_.list_page_size == std::nullopt`, all items return in one page with no `nextCursor` and any supplied `cursor` returns `-32602` regardless of generation. When `list_page_size >= 1`, `nextCursor` embeds the snapshot's current category generation. |

| Trade-off: cursor generation scope | Rationale | Outcome |
|---|---|---|
| Per-list-method generation (`4` counters matching `list_method`) | Prevents unrelated dynamic mutations from aborting active pagination on other lists; zero cursor layout change; preserves generation `0` on unmutated lists | Accepted |
| Single global `registry_generation` | Adding a resource or completion spuriously invalidates in-progress `tools/list` cursors | Rejected |

---

## 4. Server-to-Client Notification Pipeline & Session Methods

All server-to-client notifications conform to MCP `2025-11-25` wire schemas verified against `@modelcontextprotocol/core@2.4.0`, `@modelcontextprotocol/client@2.4.0`, and Python `mcp@2.4.1`.

### 4.1 `notifications/progress`

- **Sink binding:** For every dispatched worker request, `server` creates a stack-scoped `bound_request_sinks` implementation bound to `(*this, op, context)` for the synchronous duration of `application(req, bound_context, *snap)`. `detail::owned_executor` requires no signature or layout changes.
- **No capability flag required:** Active whenever the client provides a valid `_meta.progressToken` (`string`, `int64_t`, or `uint64_t`; invalid token types already fail with `-32602` per `ADR-006`).
- **Validation and filtering:**
  1. Check `if (policy_.in_filter_scope()) return false;` at entry (blocks re-entrant progress emission even when `message` is empty).
  2. Reject non-finite `progress` or non-finite `total` (`!std::isfinite(...)`) → return `false`.
  3. If `!message.empty()`, run `policy_.filter("notifications/progress", message, filter_ctx)` (`valid_text` + optional `filter_output`, with `sinks` centrally stripped inside `server_policy::filter`). Rejection or exception drops the notification and returns `false`.
  4. Wire params: `{"progressToken": token, "progress": value}` plus optional `"total"` (omitted if `!total.has_value()`) and optional `"message"` (omitted if empty after filtering).
- **Suppression & ordering:** Under `server::mutex_`, verify `!op->cancelled && serving() && protocol_ == connection::ready` before admission. Because `emit_progress` admits synchronously on the worker before `application()` returns, emitted progress notifications are strictly ordered ahead of the request's final JSON-RPC response, and cease immediately upon cancellation or `stop()`.

### 4.2 `logging/setLevel` and `notifications/message`

- **Capability gating:** Enabled iff `options_.enable_logging == true` (advertised as `"logging": {}`). When disabled:
  - `logging/setLevel` returns `-32601 Method not found`.
  - `ctx.can_log()`, `ctx.log(...)`, and `server::notify_log(...)` return `false` and emit nothing.
- **RFC 5424 levels (`synapse::log_level`):** Exact lowercase ascending severity mapping:
  `"debug" (0) < "info" (1) < "notice" (2) < "warning" (3) < "error" (4) < "critical" (5) < "alert" (6) < "emergency" (7)`.
  Initial session threshold is `options_.default_log_level` (default `log_level::info`). A message is eligible iff `static_cast<int>(level) >= static_cast<int>(active_log_level_)`.
- **`logging/setLevel` dispatch & validation:**
  - Handled on the reader control plane (after `protocol_ == connection::ready` and `_meta.progressToken` validation), executing in $O(1)$ time with zero application callbacks so hosts can adjust log verbosity even while a long-running handler is executing on the worker and without consuming `max_pending_requests` slots.
  - Pre-`ready` calls return `-32600 Server is not initialized`.
  - Requires `params` to be a JSON object with string `"level"` matching one of the 8 exact lowercase RFC 5424 strings; missing, non-string, uppercase, or unknown values return `-32602 Invalid params`. Unknown extra top-level keys in `params` are ignored (consistent with `initialize`, `tools/call`, `resources/read`, and TS/Python SDKs), while an explicit non-object `_meta` or invalid `_meta.progressToken` fails with `-32602` during post-ready validation.
  - On success, updates `active_log_level_` under `server::mutex_` and returns strict `EmptyResult` `{}` (no extra keys, required by `EmptyResultSchema = ResultSchema.strict()`).
- **`notifications/message` wire format and anti-bypass policy:**
  - Wire params: `{"level": "<rfc5424>", "data": <json>}` with optional `"logger": "<string>"` (omitted when empty after filtering). `"data"` is **always present** on the wire (including JSON `null`, required by both TS Zod and Python Pydantic schemas).
  - **Cancellation:** Unlike `notifications/progress`, `ctx.log(...)` remains permitted during graceful cooperative-cancellation cleanup as long as `options_.enable_logging && serving() && protocol_ == connection::ready`.
  - **Anti-bypass enforcement:**
    1. Immediately reject active `policy_.in_filter_scope()` re-entrancy or out-of-range `log_level` enum values (`return false`). For out-of-band `server::notify_log(...)`, enter `callback_scope scope(this);` before calling `policy_.filter(...)`.
    2. Pre-check `options_.enable_logging && serving() && protocol_ == connection::ready && level >= active_log_level_` before allocating/filtering.
    3. If `!logger.empty()`, pass `logger` through `policy_.filter("notifications/message", logger, filter_ctx)`. Rejection drops the notification; empty filtered result omits `"logger"`.
    4. Validate `data` with recursive `detail::valid_structured_json(data)` (max depth `64`, finite floats, no binary/discarded values, every object key and string leaf passes `server_policy::valid_text`).
    5. When `options_.filter_output` is installed:
       - If `data.is_string()`, pass the raw string value through `policy_.filter("notifications/message", str, filter_ctx)` and emit the filtered JSON string.
       - Otherwise (object, array, number, bool, null), serialize `dumped = data.dump()`, pass `dumped` through `policy_.filter("notifications/message", dumped, filter_ctx)`, and if modified, **first check `!detail::exceeds_json_depth(*filtered, max_structured_json_depth)`** (reusing `include/synapse/detail/stdio_framer.hpp` so deeply nested hook output cannot cause unbounded parser recursion), then re-parse with `nlohmann::json::parse(*filtered, nullptr, false)` and re-validate with `valid_structured_json`. Any depth-limit, parse, validation, or policy failure fails closed (drops notification, returns `false`), matching `ADR-006 §2`.
    6. Under `server::mutex_`, re-check `serving() && protocol_ == connection::ready && level >= active_log_level_` (closes race with concurrent `logging/setLevel` or `stop()`) and admit via `emit_notification_locked`.

### 4.3 `notifications/{tools,resources,prompts}/list_changed`

- **Methods:** `notifications/tools/list_changed`, `notifications/resources/list_changed`, `notifications/prompts/list_changed`.
- **Wire shape:** `{"jsonrpc": "2.0", "method": "notifications/<category>/list_changed"}` (`params` omitted; verified accepted by both TS `2.4.0` and Python `2.4.1`).
- **Emission rules:**
  - Emitted only when `serving() && protocol_ == connection::ready && options_.enable_<category>_list_changed` and the committed mutation modified that category (`resource_templates` mutations map to `notifications/resources/list_changed`, as MCP `2025-11-25` defines no separate template change notification).
  - `update_registry(batch)` coalesces multiple operations within one batch to **at most one** notification per changed category, emitted in deterministic order (`tools`, `resources`, `prompts`).
  - Failed mutations emit zero notifications.
  - If an admitted snapshot commit cannot push `list_changed` due to transport backpressure, the mutation itself still succeeds (generation has advanced so stale cursors fail with `-32602`).

### 4.4 `resources/subscribe`, `resources/unsubscribe`, and `notifications/resources/updated`

- **Capability gating:** Enabled iff `options_.enable_resource_subscriptions == true` (advertised as `capabilities.resources.subscribe = true`). When disabled, both `resources/subscribe` and `resources/unsubscribe` return `-32601 Method not found` and `notify_resource_updated` returns `false`.
- **Execution context:** Both `resources/subscribe` and `resources/unsubscribe` run on the single application worker (alongside `resources/list` and `resources/read`), keeping RFC 6570 template matching off the reader thread and preserving FIFO causal order with preceding dynamic tool calls that register/unregister resources.
- **`resources/subscribe` (`params: { uri: string, _meta?: object }` → `{}`):**
  1. Disabled → `-32601 Method not found`.
  2. Missing/non-object `params`, missing/non-string `uri`, or `!detail::valid_resource_uri(uri)` → `-32602 Invalid params`. Unknown extra top-level keys in `params` are ignored, while an explicit non-object `_meta` or invalid `_meta.progressToken` returns `-32602`.
  3. **Off-lock matching and node pre-allocation:** Match `uri` against `checked_snap->resources` (exact) or `checked_snap->resource_templates` (RFC 6570 match) completely **outside** `server::mutex_`. If unmatched → emit `-32002 Resource not found` (matching `ADR-002` and `resources/read`). If matched, pre-allocate a `std::set<std::string, std::less<>>::node_type` via a local one-element set `extract()` outside `server::mutex_` so insertion cannot throw `std::bad_alloc` inside the commit critical section.
  4. **Atomic cancellation-checked commit & response admission under `server::mutex_`:**
     - Acquire `server::mutex_`.
     - If `op->cancelled || !serving()`, release `server::mutex_` and return (neither `subscriptions_` mutated nor `{}` emitted — zero zombie subscription on concurrent cancellation).
     - Compare `auto cur = snapshot_.load(std::memory_order_relaxed);`. If `cur != checked_snap`, **release `server::mutex_`**, re-evaluate `cur->matches_resource_uri(uri)` **outside** `server::mutex_` (zero template matching under lock), return `-32002` if removed, else update `checked_snap = std::move(cur)` and retry step 4.
     - **Idempotent:** If `subscriptions_.contains(uri)`, admit strict `EmptyResult` `{}` via `emit(...)` in this same critical section without consuming an extra slot (succeeds even when `subscriptions_.size() == max_resource_subscriptions`).
     - **Bounded capacity:** If `subscriptions_.size() >= options_.max_resource_subscriptions`, admit Synapse admission error **`-32053`** (`"Subscription limit reached"`, `error.data = {"reason": "subscription_limit"}`) via `emit(...)` in this same critical section.
     - Otherwise, admit strict `EmptyResult` `{}` via `ok = emit(reply, req.method)` AND (if `ok`) commit `subscriptions_.insert(std::move(node))` (allocation-free, `noexcept`) and increment `subscriptions_version_` inside the **exact same `server::mutex_` critical section**. Because response admission and subscription activation share one critical section, no concurrent `notify_resource_updated(uri)` can ever emit `notifications/resources/updated` ahead of the `resources/subscribe` `{}` response on the wire, and a failed `emit` never leaves an orphaned subscription.
- **`resources/unsubscribe` (`params: { uri: string, _meta?: object }` → `{}`):**
  1. Disabled → `-32601 Method not found`.
  2. Invalid `params` or `!detail::valid_resource_uri(uri)` → `-32602 Invalid params` (unknown extra keys ignored; invalid `_meta` fails with `-32602`).
  3. **Atomic cancellation-checked commit & response admission under `server::mutex_`:** Inside one `server::mutex_` critical section, verify `!op->cancelled && serving()`, admit strict `EmptyResult` `{}` via `ok = emit(reply, req.method)`, and (if `ok`) erase `uri` from `subscriptions_` if present (`noexcept`, idempotent for unsubscribed, unknown, or auto-pruned URIs). A cancelled `resources/unsubscribe` never mutates `subscriptions_`, and no `notifications/resources/updated` can emit after `{}` hits the wire queue.
- **`notifications/resources/updated` (`server::notify_resource_updated(std::string_view uri) noexcept`):**
  - Requires `options_.enable_resource_subscriptions` and `detail::valid_resource_uri(uri)`.
  - Under `server::mutex_`, checks `serving() && protocol_ == connection::ready && subscriptions_.contains(uri)` (zero allocation on unsubscribed URIs), constructs `{"jsonrpc": "2.0", "method": "notifications/resources/updated", "params": {"uri": uri}}`, and admits via `emit_notification_locked`.
- **Automatic pruning and teardown:** Removing a static resource or template atomically prunes any `subscriptions_` entry no longer matched by any remaining static resource or template in the new snapshot using §2.2's off-lock `subscriptions_version_` evaluation (preventing capacity leaks on dynamic churn while never running RFC 6570 matching under `server::mutex_`, and preserving subscriptions still matched by another template/resource). `stop()` clears `subscriptions_`.

### 4.5 Frame-size cap, transport backpressure, and error-code contract

Every outbound notification passes `emit_notification_locked(const nlohmann::json& wire) noexcept` under `server::mutex_`:

1. Check `detail::server_policy::frame_fits(wire, transport_frame_limit_())` before invoking `transport_send_`.
2. Call `transport_send_(wire)`.

| Failure condition | RPC Response (`emit`) | Server Notification (`emit_notification_locked`) |
|---|---|---|
| Encoded frame > `max_encoded_frame_bytes()` | Sanitized fallback (`tool_failure` or `-32603`); stops only if fallback also overflows (`ADR-002`) | Drops notification, returns `false` (`noexcept`); **session stays healthy** |
| Writer queue full (`sdk_errc::resource_exhausted`) | Calls `stop()` (`ADR-002`) | Drops notification, returns `false` (`noexcept`); **session stays healthy** |
| Transport closed / I/O failure (`invalid_state`, `io_error`) | Calls `stop()` | Returns `false` (`noexcept`); transport owns `io_error` closure via `begin_close` |
| Policy / validation / NaN / Inf / re-entrant `filter_output` / exception | Sanitized `isError: true` or `-32603` | Caught inside `noexcept` boundary, drops notification, returns `false`; **session stays healthy** |

**Updated Synapse admission error registry (`-32050`..`-32053`, never emitted for notifications):**

| Code | `error.data.reason` | Trigger |
|---|---|---|
| `-32050` | `"access_denied"` | `allow_tool` denied `tools/call` (`ADR-002`) |
| `-32051` | `"rate_limited"` | Tool token bucket exhausted (`ADR-002`) |
| `-32052` | `"queue_full"` | Application worker queue at `max_pending_requests` (`ADR-002`) |
| `-32053` *(new)* | `"subscription_limit"` | `resources/subscribe` exceeds `max_resource_subscriptions` |

---

## 5. Deep-Module Decomposition (`include/synapse/detail/`)

To keep [include/synapse/server.hpp](../../include/synapse/server.hpp) strictly under `800` lines (currently `721` lines) and expose pure unit/fuzz seams without duplicating parser logic, `v0.6.0` introduces two internal headers alongside narrow updates to existing headers:

| Header | Role & depth | Line budget / boundary |
|---|---|---|
| `include/synapse/detail/registry.hpp` *(new)* | `registry_snapshot`, `registered_*` shared entries, descriptor/schema/template validators, `synapse::registry_batch`, copy-on-write staging, per-category generation tracking, completion cascade cleanup, and `matches_resource_uri` | Pure data-plane engine with zero transport/mutex coupling; hoists ~160 lines of registration/validation out of `server.hpp` |
| `include/synapse/detail/notifications.hpp` *(new)* | RFC 5424 `valid_log_level`, `log_level_name`, `parse_log_level`, `log_level_enabled`, `parse_set_level_params`, `parse_resource_subscription_params`, `encode_progress_notification`, `encode_log_notification` (reusing `detail::exceeds_json_depth` from `stdio_framer.hpp`), `encode_list_changed_notification`, `encode_resource_updated_notification` | Pure wire parser/codec seam shared directly with `fuzz_notification_codec` |
| `include/synapse/detail/server_policy.hpp` *(small edit)* | Adds `filter_mutex_` serialization, centralized `sinks = inactive` stripping before invoking `options_.filter_output`, and `thread_local` `filter_scope` re-entrancy guard inside `server_policy::filter` | Preserves `valid_text`, `frame_fits`, `allow`, `consume` |
| `include/synapse/handlers.hpp` *(small edit)* | Adds `can_emit_progress()` and `can_emit_log()` virtuals on `detail::request_sinks`; updates `request_context::can_report_progress()` and `can_log()` | Zero change to `request_context` data members or aggregate status |
| `include/synapse/server_options.hpp` *(small edit)* | Appends the 7 defaulted v0.6.0 options | Preserves `std::is_aggregate_v<server_options>` |
| `include/synapse/protocol.hpp` *(1-line edit)* | Updates `server_info::version` default to `"0.6.0"` | — |
| `include/synapse/server.hpp` *(refactored)* | Lifecycle, protocol state machine, 4-level lock hierarchy, atomic `snapshot_`, `subscriptions_`, `active_log_level_`, `bound_request_sinks`, request dispatch delegating to `detail/registry.hpp` and `detail/notifications.hpp` | Hard cap **`< 800` lines** |

`include/synapse/detail/pagination.hpp` and `include/synapse/detail/owned_executor.hpp` require no breaking changes (`paginate_static` already accepts `std::uint64_t generation = 0`).

---

## 6. Shift-Left Security & Fuzzing Plan

Per Roadmap invariant #4, every new untrusted wire parser ships with a production-seam fuzz harness in `v0.6.0`, expanding the suite from five to six targets:

| Target | Production header seam | Fuzz harness | Corpus directory |
|---|---|---|---|
| `stdio_framing` | `include/synapse/detail/stdio_framer.hpp` | `tests/fuzz/fuzz_stdio_framing.cpp` | `tests/fuzz/corpus/stdio_framing/` |
| `message_decoder` | `include/synapse/detail/message_decoder.hpp` | `tests/fuzz/fuzz_message_decoder.cpp` | `tests/fuzz/corpus/message_decoder/` |
| `uri_validator` | `include/synapse/detail/uri.hpp` | `tests/fuzz/fuzz_uri_validator.cpp` | `tests/fuzz/corpus/uri_validator/` |
| `uri_template` | `include/synapse/detail/uri_template.hpp` | `tests/fuzz/fuzz_uri_template.cpp` | `tests/fuzz/corpus/uri_template/` |
| `cursor_codec` *(expanded)* | `include/synapse/detail/pagination.hpp` | `tests/fuzz/fuzz_cursor_codec.cpp` | `tests/fuzz/corpus/cursor_codec/` *(adds non-zero & mismatch generations)* |
| `notification_codec` *(new)* | `include/synapse/detail/notifications.hpp` + `detail::parse_progress_token` | `tests/fuzz/fuzz_notification_codec.cpp` | `tests/fuzz/corpus/notification_codec/` |

`fuzz_notification_codec.cpp` exercises untrusted JSON inputs across `parse_set_level_params`, `parse_resource_subscription_params`, `parse_progress_token`, `encode_progress_notification` (including NaN/±Inf and control bytes), and `encode_log_notification` (deeply nested JSON, invalid UTF-8, C0/DEL bytes, redacting `filter_output`). All six targets are wired across `tests/fuzz/CMakeLists.txt` (`6/6` portable `synapse.fuzz.replay.*` CTests), `.github/workflows/ci.yml` (`6 x 30s` PR `libFuzzer` + ASan/UBSan smoke and `clang-tidy-19 --warnings-as-errors=*` covering `registry.hpp` and `notifications.hpp`), and `.github/workflows/fuzz-nightly.yml` (`6 x 600s` deep fuzzing, preserving `permissions: contents: read`, SHA-pinned actions, and zero SkillSpector `PE5` findings).

---

## 7. Era Mapping (`2025-11-25` Stateful → `2026-07-28` Stateless in `v0.9.0`)

Per Roadmap invariant #6 and verified against the `2026-07-28` schemas in `@modelcontextprotocol/core@2.4.0` and Python `mcp@2.4.1`, every stateful feature added in `v0.6.0` locks its `v0.9.0` (`ADR-010`) mapping now:

| `v0.6.0` feature | `2025-11-25` stateful behavior (`v0.6.0`) | `2026-07-28` stateless mapping (`v0.9.0` / `ADR-010`) |
|---|---|---|
| **`notifications/progress`** (`request_context::report_progress`, `_meta.progressToken`) | Bound to the active request's `_meta.progressToken`; suppressed on cancellation/stop/non-ready; no capability flag required. | **Preserved per-request (stateless):** `_meta.progressToken` remains scoped to a single request-response stream (stdio or HTTP response stream in `v0.10.0`) with zero cross-request session state; in `v0.9.0` continuation/MRTR or `tasks` flows, progress binds to the active step or task execution token. |
| **`logging/setLevel` & `notifications/message`** (`request_context::log`, `server::notify_log`) | Stateful per-session RFC 5424 threshold (`active_log_level_`), advertised via `capabilities.logging = {}`; `-32601` when disabled. | **Deprecated & explicitly disabled in `modern_2026_07_28` mode (SEP-2577):** MCP `2026-07-28` deprecates `logging/setLevel`, `notifications/message`, and `_meta["io.modelcontextprotocol/logLevel"]` in favor of stderr / OpenTelemetry (`v1.3`). In `modern_2026_07_28` mode, `server/discover` omits `logging`, `logging/setLevel` returns `-32601`, and `ctx.can_log()` / `notify_log()` return `false`. Full `v0.6.0` behavior remains active in `legacy_2025_11_25` (and `dual` when serving `2025-11-25`). |
| **Dynamic registry, `notifications/*/list_changed`, & generation-tagged pagination cursors** | Immutable `registry_snapshot`; per-list `generation_be64` invalidates stale cursors with `-32602`; unsolicited `list_changed` push when `ready` and `enable_*_list_changed == true`. | **Snapshot-swap & generation-tagged cursors carry over unchanged (100% stateless):** `server/discover` and `*/list` read the current `registry_snapshot`, and the self-contained 24-byte cursor (`generation_be64`) needs zero server-side cursor state. **Push change:** MCP `2026-07-28` replaces unsolicited `list_changed` push with opt-in `subscriptions/listen` (`SubscriptionFilter`: `toolsListChanged`, `promptsListChanged`, `resourcesListChanged`) + `notifications/subscriptions/acknowledged` + `_meta["io.modelcontextprotocol/subscriptionId"]`. Unsolicited push is suppressed in `modern_2026_07_28` mode (`ADR-010`). |
| **`resources/subscribe`, `resources/unsubscribe`, & `notifications/resources/updated`** (`server::notify_resource_updated`) | Stateful per-session bounded `subscriptions_` set (`max_resource_subscriptions`), advertised via `capabilities.resources.subscribe = true`; `-32601` disabled, `-32002` unknown URI, `-32053` cap. | **Explicitly disabled in `modern_2026_07_28` stateless mode; superseded by `subscriptions/listen`:** per-session subscription state does not exist in stateless `2026-07-28`. In `modern_2026_07_28` mode, `resources/subscribe` and `resources/unsubscribe` return `-32601` and unsolicited `notifications/resources/updated` is suppressed; `ADR-010` maps resource-change delivery to `subscriptions/listen` (`SubscriptionFilter.resourceSubscriptions`) scoped by `_meta["io.modelcontextprotocol/subscriptionId"]`. |

---

## 8. Consequences, Existing Test Impact, and Exit Gate Criteria

### Scope limits (Constitution §5)

- **Single worker unchanged:** Pluggable executors (`manual_executor`, bounded thread pool), per-tool deadlines (`request_context.deadline`), and benchmarked hot-path optimizations remain deferred to `v0.7.0` (`ADR-008`).
- **No `2026-07-28` wire negotiation or HTTP transport:** Deferred to `v0.9.0` (`ADR-010`) and `v0.10.0` (`ADR-011`).
- **No server-initiated requests:** `sampling/*`, `roots/list`, and `elicitation/*` remain outside this profile.

### Bounded impact on existing tests

Because capability flags default to `false` and initial `configuring` generation stays `0`, all existing static capability, `-32601`, and pagination assertions remain intact. Exactly eight existing test sites require planned updates in Phase 2:

1. **Six ADR-002 frozen-registry sites** (`tests/server_ownership.cpp:148-161`, `tests/tools.cpp:37,437-452`, `tests/resources.cpp:48`, `tests/prompts.cpp:78`, `tests/completion.cpp:517-536`): update post-`start()` checks to assert dynamic mutation succeeds while `running` and fails with `sdk_errc::invalid_state` in `stopping`/`stopped` (keeping failed-`start()` / `stopped` checks intact).
2. **Two `v0.5.0` inactive-sink sites** (`tests/rich_surface.cpp:1445-1589`, `tests/consumer/main.cpp:97-100,175`): update to verify active `notifications/progress` emission on valid `_meta.progressToken` while verifying `can_log() == false` when `enable_logging == false`.

### Exit gate criteria

Completion of `v0.6.0` requires reproducible verification evidence for all seven gates:

1. **API, structural, and schema invariants:** All public option/descriptor/result structs satisfy `std::is_aggregate_v<T>`; [server.hpp](../../include/synapse/server.hpp) remains strictly `< 800` lines; zero new third-party dependencies in `synapse::mcp`; Draft 2020-12 schema qualification suite passes `1,302/1,302` (`0` skips).
2. **Unit and adversarial notification/dynamic suites:**
   - `tests/notifications.cpp`: `notifications/progress` (all 3 token types, NaN/±Inf rejection, `valid_text` + `filter_output` on `message`, cancel/stop/pre-ready suppression, re-entrant `filter_output` guard including empty-message progress and RPC `filter_output` seeing inactive `sinks`, frame-size overflow + backpressure `noexcept` drop without session teardown); `logging/setLevel` + `notifications/message` (`-32601` disabled, `-32602` invalid/uppercase/missing level & invalid `_meta`, ignored unknown `params` keys, strict `{}` result, RFC 5424 threshold filtering across all 8 levels, recursive `valid_structured_json` + depth cap + `exceeds_json_depth` re-parse guard + `filter_output` anti-bypass on `logger` and string/structured `data`, `ctx.log` permitted during cooperative-cancellation cleanup, external `notify_log` entering `callback_scope` so `filter_output` calling `wait()` returns `invalid_state`, empty `logger` omission, `data: null` acceptance); `resources/subscribe`/`unsubscribe`/`updated` (`-32601` disabled, `-32602` bad URI, `-32002` unknown URI, template-matched URI subscription, `-32053` `subscription_limit`, idempotency, atomic cancel-safe commit and `{}`-before-`updated` wire ordering, auto-prune on unregister, delivery only for subscribed URIs).
   - `tests/dynamic_registry.cpp`: `register`/`replace`/`unregister` + `update_registry(registry_batch)` across all 5 categories in `configuring`/`starting`/`running`; `stopping`/`stopped` `invalid_state` rejection; atomic rollback on validation/schema failure; `list_changed` gating (`ready` + opt-in) and batch coalescing; per-category generation (`0` through `configuring`, `+1` post-`start()`, `-32602` stale cursor isolation); completion cascade cleanup; non-deadlocking re-entrant mutation and `notify_*` from handler callbacks and `filter_output`.
3. **TSan concurrent stress gate (`tests/tsan_stress.cpp`):** Multi-threaded stress suite running under ThreadSanitizer (narrow seccomp in CI; `setarch x86_64 -R` locally) driving concurrent dynamic mutations + `notify_log` + `notify_resource_updated` + client RPCs (`*/list` pagination, `tools/call` progress/log, `resources/read`, `resources/subscribe`/`unsubscribe`, `logging/setLevel`, `notifications/cancelled`) + clean `stop()`/`wait()` — zero data races, zero deadlocks, zero leaks.
4. **Matrix, packaging, and offline parity:** Passing Debug, Release (`-O2 -Wall -Wextra -Wpedantic`, zero warnings), ASan+UBSan, TSan across the CI matrix; relocatable `find_package(synapse_mcp 0.6.0 CONFIG REQUIRED)` consumer (rejecting `0.7.0`, exercising dynamic mutation, progress, logging, and subscriptions); air-gapped offline build (`--network none` Docker in CI; `unshare -r -m -n` + `:ro` locally) + tamper negative controls; deterministic SPDX 2.3 and CycloneDX 1.5 SBOM validation for `0.6.0`.
5. **Shift-left security gates:** `6/6` portable `synapse.fuzz.replay.*` CTests across GCC, Clang, and MSVC; `6 x 30s` PR `libFuzzer` + ASan/UBSan smoke runs and `clang-tidy-19 --warnings-as-errors=*` on `Linux Clang 19`; `6 x 600s` nightly workflow updated with `PE5 = 0` SkillSpector findings in `.github/`.
6. **Multi-host interoperability evidence:** Updated `examples/native_status` opting into v0.6.0 capabilities with deterministic fixture tools triggering progress, logs, resource updates, and dynamic mutation (`list_changed`); sanitized transcripts + SHA-256 checksums in `docs/verification/v0.6.0.md` across `@modelcontextprotocol/client` `2.4.0` (Node), Official Python MCP SDK `mcp` `2.4.1` (independent language/codec), and MCP Inspector `2.12.0` CLI (shared TS SDK lineage disclosed), verified by extended `tests/interop/check-transcripts.mjs` validating `serverNotifications` with positive and negative controls.
7. **Hosted CI and release ledger closeout:** All hosted GitHub Actions CI jobs green on the release commit, plus `docs/releases/v0.6.0.md` and [ROADMAP](../../ROADMAP.md) updated to `Done`.

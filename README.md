<h1 align="center">Synapse MCP</h1>

<p align="center">
  <strong>Bring native application state to an MCP host.</strong><br>
  A header-only C++23 server core for local stdio integrations.
</p>

<p align="center">
  <a href="https://github.com/ptai-eng/synapse-mcp/releases/tag/v0.5.0"><img src="https://img.shields.io/badge/release-v0.5.0-475569?style=flat-square" alt="Release v0.5.0"></a>
  <a href="#quick-start"><img src="https://img.shields.io/badge/C%2B%2B-23-2f6f8f?style=flat-square" alt="C++23"></a>
  <a href="#verified-scope-and-limits"><img src="https://img.shields.io/badge/MCP-2025--11--25-475569?style=flat-square" alt="MCP 2025-11-25"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-475569?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#quick-start">Quick Start</a> ·
  <a href="#embed-in-your-application">Embedding</a> ·
  <a href="#runtime-architecture">Architecture</a> ·
  <a href="#verified-scope-and-limits">Verification</a> ·
  <a href="#security-scan-and-reviewed-warnings">Security</a>
</p>

---

Expose **tools, resources, resource templates, prompts, completions, and live notifications** from your C++23 application over host-launched stdio. Synapse handles JSON-RPC framing, Draft 2020-12 schema validation, policy filtering, dynamic snapshot-swap registries, and owned application work; your application supplies state, operations, and domain permissions.

**Latest published release: [v0.5.0](https://github.com/ptai-eng/synapse-mcp/releases/tag/v0.5.0)** (`8fc5587`, [release notes](docs/releases/v0.5.0.md), [verification](docs/verification/v0.5.0.md)). **`master` implements `v0.6.0`** ([ADR-007](docs/decisions/0007-notifications-and-dynamic-capabilities.md), [v0.5.0 → v0.6.0 migration](docs/migration/v0.5-to-v0.6.md), [local verification](docs/verification/v0.6.0.md), [release notes draft](docs/releases/v0.6.0.md)) — local independent gates are verified on `132a83c`, while hosted CI and the `v0.6.0` tag/release remain pending push authorization.

> [!IMPORTANT]
> Synapse MCP is a pre-1.0 header-only C++23 SDK (`SameMinorVersion` CMake packaging). Read the migration guides before upgrading ([v0.2 → M1](docs/migration/v0.2-to-m1.md), [v0.4 → v0.5](docs/migration/v0.4-to-v0.5.md), [v0.5 → v0.6](docs/migration/v0.5-to-v0.6.md)) and see [ROADMAP.md](ROADMAP.md) for the release ledger.

## Quick Start

You need Git, CMake 3.20+ and a C++23 compiler/standard library with `std::expected`. CMake uses checked-in nlohmann/json 3.11.3 and fetches pinned jsoncons/SRELL sources with the qualified schema correction. The first uncached configure needs network access. Tests also fetch pinned Catch2 and schema fixtures. See [dependency versions, correction and notices](docs/third-party.md).

### Windows (PowerShell)

With Visual Studio 2022 C++ tools v143 14.44 and Windows SDK 10.0.26100.0 installed:

```powershell
git clone --no-checkout https://github.com/ptai-eng/synapse-mcp.git "Synapse checkout"
git -C "Synapse checkout" checkout --detach v0.5.0
cmake -S "Synapse checkout" -B "Synapse reference build" -G "Visual Studio 17 2022" -A x64 -T "v143,version=14.44" "-DCMAKE_SYSTEM_VERSION=10.0.26100.0" -DSYNAPSE_MCP_BUILD_EXAMPLES=ON -DSYNAPSE_MCP_BUILD_TESTS=OFF
cmake --build "Synapse reference build" --config Debug --target native_status --parallel 2
```

The executable is `Synapse reference build/examples/Debug/native_status.exe`. An MCP host launches it with no arguments and pipe-backed stdin/stdout. Use its absolute path in your host's stdio configuration. Stdout carries UTF-8 newline-delimited JSON-RPC; send diagnostics to stderr. Running it in a human console is not an interactive demonstration.

### Linux

With the qualified GCC 14.4/libstdc++ environment and Ninja available, start in an empty working directory:

```sh
git clone --no-checkout https://github.com/ptai-eng/synapse-mcp.git "Synapse checkout"
git -C "Synapse checkout" checkout --detach v0.5.0
cmake -S "Synapse checkout" -B "Synapse Linux build" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DSYNAPSE_MCP_BUILD_EXAMPLES=ON -DSYNAPSE_MCP_BUILD_TESTS=OFF
cmake --build "Synapse Linux build" --target native_status --parallel 2
```

Linux produces `Synapse Linux build/examples/native_status`. The [CI workflow](.github/workflows/ci.yml) pins the exact qualified container and tool setup. A different compiler or standard library requires separate qualification.

### What the reference exposes

[Native reference source](examples/native_status.cpp) exposes application-owned state through:

| MCP entry | Behavior |
|---|---|
| Tool `app.status` | Increments the status-tool invocation counter, emits `notifications/resources/updated` for `app://status` if subscribed, and returns a schema-validated structured snapshot (`outputSchema` + `structuredContent` + fallback text). |
| Tool `app.progress_demo` | Emits deterministic `notifications/progress` updates and RFC 5424 `notifications/message` logs (`v0.6.0`). |
| Tool `app.mutate_demo` | Exercises runtime dynamic tool/resource mutation (`notifications/*/list_changed`) and resource-update notifications (`v0.6.0`). |
| Resources `app://status`, `app://badge.png` | Read the JSON snapshot (without incrementing the counter) and a 68-byte binary PNG `blob`. |
| Resource template `app://metrics/{section}` | Serves `runtime` and `counters` slices via RFC 6570 template matching (`resources/templates/list` and `resources/read`). |
| Prompt `explain_status` | Returns a prompt message (and optional `detailed` embedded resource) referencing the snapshot; supports `completion/complete` for `style` and `section`. |

Snapshots include uptime, the counter, and its scope. Pass `--page-size=<N>` to enable cursor pagination. See [docs/verification/v0.5.0.md](docs/verification/v0.5.0.md) (published `v0.5.0`) and [docs/verification/v0.6.0.md](docs/verification/v0.6.0.md) (local `v0.6.0` verification) for multi-host transcripts.

## Embed in your application

Link `synapse::mcp` via `find_package(synapse_mcp CONFIG REQUIRED)` (installed via `cmake --install`, `SameMinorVersion` — `0.5.0` on the published tag, `0.6.0` on `master`), `FetchContent`, or `add_subdirectory`. It propagates C++23, Threads, and required headers; SDK examples/tests default `OFF` when embedded.

```cmake
cmake_minimum_required(VERSION 3.20)
project(my_app LANGUAGES CXX)
add_subdirectory("../Synapse checkout" synapse-sdk)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE synapse::mcp)
```

Put this in `main.cpp` beside your application's `CMakeLists.txt`:

```cpp
#include <synapse/server.hpp>

int main() {
    std::string application_text = "ready";
    synapse::stdio_transport transport;
    synapse::server server(transport, {.name = "my-app", .version = "1.0.0"});
    auto registered = server.register_tool(
        {.name = "app.status",
         .description = "Read application state",
         .inputSchema = nlohmann::json{{"type", "object"}, {"additionalProperties", false}}},
        [&application_text](const nlohmann::json&, const synapse::request_context&)
            -> std::expected<synapse::tool_result, synapse::handler_error> {
            return synapse::tool_result::from_text(application_text);
        });
    if (!registered || !server.start()) return 1;
    if (!server.wait()) return 1;
}
```

Keep captured application state and the borrowed transport alive through server destruction and joined work; the declaration order above does that. On `master` (`v0.6.0`, [ADR-007](docs/decisions/0007-notifications-and-dynamic-capabilities.md)), tools, resources, templates, prompts, and completions can also be registered, replaced, unregistered, or atomically batch-updated via `server.update_registry(synapse::registry_batch)` while running (opt-in `listChanged`, `resources.subscribe`, and `logging` capability flags default to `false` to preserve static behavior). Construct/destroy the server on its owner thread and coordinate external access to your state. Application handlers and `allow_tool` run on one owned worker; `filter_output` is serialized across threads.

For long work, poll `request_context.stop.stop_requested()`. `stop()` requests cancellation and interrupts SDK-owned I/O; the owner calls `wait()` to join. A non-cooperative callback can delay destruction until it returns. A timed `wait_for()` returning `false` still requires live state, transport and server. The [migration guide](docs/migration/v0.2-to-m1.md) covers callback restrictions, typed errors and the v0.2 API changes, including removed reverse server requests.

To check the supplied downstream consumer, use **Windows PowerShell** from the directory containing the checkout:

```powershell
cmake -S "Synapse checkout/tests/consumer" -B "Synapse consumer build" -G "Visual Studio 17 2022" -A x64 -T "v143,version=14.44" "-DCMAKE_SYSTEM_VERSION=10.0.26100.0"
cmake --build "Synapse consumer build" --config Debug --parallel 2
& ".\Synapse consumer build\Debug\synapse_consumer.exe"
```

This fixture checks source-tree linking, propagation of C++23 from a C++17 parent, dependency include roots and schema behavior.

## Runtime architecture

A host launches the application and exchanges UTF-8 newline-delimited JSON-RPC over stdin/stdout. Native transport code frames input and bounds buffered output; the server validates envelopes and initialization state before dispatch. Registered application handlers and policy hooks execute on one owned worker. The server owns that work but borrows the transport and application state.

| Boundary | Contract | Implementation |
|---|---|---|
| Transport | Bounded frames; interruptible SDK-owned I/O on Windows pipes and POSIX streams | [Transport](include/synapse/transport.hpp) |
| Protocol and lifecycle | MCP `2025-11-25`; atomic snapshot-swap dynamic registry (`ADR-007`), typed errors, explicit stop/join | [Server](include/synapse/server.hpp) |
| Dynamic registry & notifications | Immutable `registry_snapshot`, `registry_batch`, generation-tagged cursors, RFC 5424 logging, subscriptions | [Registry](include/synapse/detail/registry.hpp), [Notifications](include/synapse/detail/notifications.hpp) |
| Application execution | One owned worker; bounded queue; cooperative cancellation | [Executor](include/synapse/detail/owned_executor.hpp) |
| Tool inputs | Compile schemas at registration; validate arguments before callbacks | [Schema adapter](include/synapse/detail/schema_validator.hpp) |
| Local policy | Queue/rate limits, authorization hooks and output checks; application supplies domain rules | [Options](include/synapse/server_options.hpp) |

These boundaries support embedding in an existing native application. Applications must synchronize their own shared state; non-cooperative callbacks can delay shutdown. See the lifecycle requirements in the [embedding example](#embed-in-your-application).

## Verified scope and limits

- **Published `v0.5.0` hosted release gate:** [all six CI jobs passed](https://github.com/ptai-eng/synapse-mcp/actions/runs/52051360444) on tagged commit `8fc5587633482209581b9e7c8a2bdd6f2e3f1728` (`Linux GCC 14.4` none/ASan+UBSan/TSan narrow-seccomp, `Linux Clang 19` Debug+Release+Docker offline+`5x30s` `libFuzzer`+`clang-tidy-19`+SBOM, `Windows 2022` VS 14.44 Debug+Release, and `macOS AppleClang` C++23 probe honestly reporting `UNSUPPORTED`). See [docs/verification/v0.5.0.md](docs/verification/v0.5.0.md).
- **`v0.6.0` on `master` (local gates verified; hosted CI & release pending):** Independent local verification on commit `132a83c` passed `177/177` CTests (`0` warnings) across GCC 15.2.0 Release `-O2`, Debug, ASan+UBSan, and TSan (`0` races), Draft 2020-12 `1,302/1,302`, `6/6` fuzz corpus replays, relocatable `find_package(synapse_mcp 0.6.0)`, air-gapped `unshare` `:ro` offline build + `4/4` tamper controls, deterministic `0.6.0` SBOMs, and multi-host interop across `@modelcontextprotocol/client` `2.4.0`, MCP Inspector `2.12.0` CLI (shared TS SDK `2.3.1` lineage disclosed), and Official Python MCP SDK `mcp` `2.4.1` (independent codec). Hosted GitHub Actions CI and the `v0.6.0` release tag remain pending push authorization; see [docs/verification/v0.6.0.md](docs/verification/v0.6.0.md).

Other hosts (including Codex, Claude Desktop, and VS Code) and unverified OS/compiler combinations (including macOS AppleClang, which failed the `<stop_token>` probe) remain unclaimed. No performance advantage is claimed.

The `master` (`v0.6.0`) server negotiates MCP `2025-11-25` and supports tools (including `outputSchema`/`structuredContent`), rich content blocks (`text`, `image`, `audio`, `resource_link`, `embedded_resource`), resources and RFC 6570 resource templates, prompts, `completion/complete`, generation-tagged cursor pagination, `notifications/progress`, opt-in `logging/setLevel` + `notifications/message`, opt-in dynamic `notifications/*/list_changed`, and opt-in `resources/subscribe`/`unsubscribe` + `notifications/resources/updated`. Pluggable executors (`v0.7.0`), formal transport concept (`v0.8.0`), MCP `2026-07-28` negotiation (`v0.9.0`), Streamable HTTP/OAuth (`v0.10.0`), and server-initiated requests (`sampling/*`, `roots/list`, `elicitation/*`) remain outside this runtime's scope. Deprecated `v0.2` experimental headers (`client.hpp`, `process_transport.hpp`, `sse_transport.hpp`) are not installed by `cmake --install`.

Per-server queue/rate limits, tool authorization hooks and output filtering provide local controls. Applications must supply domain authorization and redaction; built-in text checks do not detect secrets or prompt injection. Read the [policy and shutdown contract](docs/migration/v0.2-to-m1.md) before integrating application code.

## Security scan and reviewed warnings

SkillSpector 2.3.11 scanned source commit `184e406` on 2026-10-29 with `--no-llm` and no suppression baseline. Its original result is **85/100, CRITICAL, DO_NOT_INSTALL**. The report contains **0 Critical, 55 High, 143 Medium and 2 Low findings**: the Critical label is the aggregate score, not an individually confirmed Critical vulnerability.

Review of all 200 retained matches classified 199 as false positives for the behavior alleged: dependency names containing `keyring`, C++ formatting/lookup tables, ordinary allocation code, documentation, and `--no-checkout` matching a `--no-check` pattern. This does not certify those dependencies or code as vulnerability-free.

**Historical High warning resolved in `v0.3.2`:** The original `v0.3.0` TSan container used `seccomp=unconfined`; `v0.3.2` replaced it with the narrow seccomp profile [`.github/seccomp/tsan-personality.json`](.github/seccomp/tsan-personality.json) plus `no-new-privileges:true`, and direct `.github/` SkillSpector scans in `v0.4.0`–`v0.6.0` report **`PE5 = 0`**. Do not use `seccomp=unconfined` in production deployments.

Read the [scope, per-rule triage and reproduction instructions](docs/security/skillspector-2026-10-29.md) alongside the [machine report](docs/security/evidence/skillspector-2026-10-29.json). The scan's `is_complete` is `false`; LLM analysis was disabled, and this agent-skill scanner is not a complete C++ security audit. Its original score has not been suppressed or replaced with a clean badge.

## Development and contributing

For the complete C++ suite, use **Windows PowerShell** after the reference configure above:

```powershell
cmake -S "Synapse checkout" -B "Synapse reference build" -DSYNAPSE_MCP_BUILD_TESTS=ON
cmake --build "Synapse reference build" --config Debug --parallel 2
ctest --test-dir "Synapse reference build" -C Debug --output-on-failure
```

Official-client tests require the pinned Node/npm tools and `SYNAPSE_MCP_BUILD_INTEROP_TESTS=ON`; follow the [focused interop commands](docs/verification/m1.md#clean-checkout-reference-and-consumer). Build the relevant targets before invoking CTest. The release CI checks the tagged source; the M1 verification record preserves earlier acceptance runs and their exact source revisions.

Start with the [M1 specification](specs/001-native-stdio-foundation/spec.md), [product/protocol decision](docs/decisions/0001-product-and-protocol.md) and [constitution](.specify/memory/constitution.md). Add behavioral tests for runtime changes and record scope decisions. The [implementation checklist](tasks/todo.md) tracks development work.

The [release README reproduction record](docs/verification/readme-2026-10-30.md) records the clean-checkout reference, consumer, embedding sample and official-client checks on `v0.3.0`, with the remaining platform limits.

## License

Synapse MCP uses the [MIT License](LICENSE). Dependencies retain their own licenses; preserve the applicable [third-party notices](docs/third-party.md) when distributing source or binaries.

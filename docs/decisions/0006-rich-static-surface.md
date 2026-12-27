# ADR-006: Rich MCP 2025-11-25 static surface, request_context v2, URI templates, completion, and static pagination

- Status: Implemented and locally verified (independent full-gate verifier PASS on `17648d8`; hosted CI and release publication pending user approval)
- Date: 2026-12-26 (local verification updated 2026-12-27)
- Applies to: Synapse MCP v0.5.0 and subsequent `0.x` releases until superseded
- Related: [ADR-001](0001-product-and-protocol.md), [ADR-002](0002-runtime-ownership.md), [ADR-003](0003-schema-validation.md), [ADR-004](0004-schema-qualification-corrections.md), [ADR-005](0005-packaging-platforms-security-policy.md), [constitution](../../.specify/memory/constitution.md), [ROADMAP](../../ROADMAP.md)

## Decision

Synapse MCP `v0.5.0` completes the static data and discovery surface of MCP `2025-11-25` while preserving every runtime-ownership and dependency invariant established in `ADR-001` through `ADR-005`.

### Hard invariants

1. **Frozen registry after `start()` (`ADR-002` unchanged):** Every registration method (`register_tool`, `register_resource`, `register_resource_template`, `register_prompt`, `register_prompt_completion`, `register_resource_template_completion`, `register_completion`) succeeds only in `lifecycle::configuring`. Calls after `start()` return `sdk_errc::invalid_state` without mutating server state. Dynamic registry mutation, snapshot-swap concurrency, and server-to-client notifications stay deferred to `v0.6.0` (`ADR-007`).
2. **Zero new third-party dependencies:** The core header-only C++23 target `synapse::mcp` keeps the exact qualified dependency set from `ADR-003` through `ADR-005` (`nlohmann/json` 3.11.3, patched `jsoncons` v1.10.0, `SRELL` 2026.07). Base64 codecs, MIME and icon validators, the RFC 6570 template engine, binary pagination cursors, and rich-content encoders live directly in standard C++23.
3. **Deep-module decomposition under `include/synapse/detail/`:** Five focused internal headers keep [server.hpp](../../include/synapse/server.hpp) under `750` lines (from `484` lines in `v0.4.0`) and expose pure production parser seams to unit tests and fuzz harnesses with zero duplicated parser logic:

| Header | Responsibility | Complexity and safety boundary |
|---|---|---|
| `include/synapse/detail/base64.hpp` | RFC 4648 Base64 and Base64URL encode, decode, and validation | $O(N)$ time and space; exact padding and zero trailing-bit checks; rejects whitespace and non-alphabet bytes |
| `include/synapse/detail/mime.hpp` | RFC 2045/6838 MIME validation, icon `src` and `sizes` checks, ISO-8601 `lastModified` validation | $O(N)$ time, zero regex; blocks `javascript:`, `file:`, non-image `data:` URIs, and control characters |
| `include/synapse/detail/uri_template.hpp` | Deterministic RFC 6570 Level 1–3 scalar compiler, validator, and matcher | Worst-case $O(N \cdot M)$ time, $O(N)$ memory, zero backtracking regex; shared directly with `fuzz_uri_template` |
| `include/synapse/detail/pagination.hpp` | Fixed 24-byte binary opaque cursor codec (CRC32 + Base64URL) and static page slicing | $O(1)$ time and stack space; shared directly with `fuzz_cursor_codec` |
| `include/synapse/detail/content_codec.hpp` | Validation, `server_policy` output filtering, binary size gating, and wire encoding for rich content and `structuredContent` | Enforces `max_binary_content_bytes` before Base64 allocation; filters both `content` blocks and serialized `structuredContent` |

## 1. Locked design decisions

Four architectural choices shape the `v0.5.0` public API and exit gate.

### Decision 1: Rich C++23 aggregate result structs with static factories

`v0.5.0` upgrades `tool_result`, `resource_result`, and `prompt_message` in [handlers.hpp](../../include/synapse/handlers.hpp) from the text-only `ADR-002` baseline to rich C++23 aggregates with static factory helpers (`tool_result::from_text`, `tool_result::from_structured`, `resource_result::from_text`, `resource_result::from_blob`, `resource_contents::from_text`, `resource_contents::from_blob`, `prompt_message::user_text`, `prompt_message::assistant_text`). Every public descriptor and result type stays a pure aggregate (`std::is_aggregate_v<T>`) with no user-declared constructors, preserving C++23 designated initializers.

Additive metadata types (`tool`, `resource`, `prompt_argument`, `prompt`, `server_info`, `server_options`) append defaulted optional members only. `using prompt_role = role;` preserves existing `prompt_role` code without source breaks.

| Option | Trade-off | Outcome |
|---|---|---|
| Upgrade `tool_result`, `resource_result`, and `prompt_message` directly to rich aggregates + static factories | One bounded `0.x` minor break (`SameMinorVersion` per `ADR-005`); single canonical representation; clean designated initializers and one-line migration via factories | Accepted |
| Keep deprecated `std::string text` alongside `content` / `contents` | Ambiguous precedence when callers populate both fields; risks silent truncation or duplication; drags dual-field serialization debt toward `v1.0.0` | Rejected |

### Decision 2: Deterministic linear/DP $O(N \cdot M)$ RFC 6570 Level 1–3 scalar engine

`include/synapse/detail/uri_template.hpp` implements a deterministic compiler and linear/DP matcher supporting RFC 6570 Level 1–3 scalar expressions: `{var}`, `{+var}`, `{#var}`, `{.var}`, `{/var}`, `{;var}`, `{?a,b}`, and `{&a,b}`, including percent-decoding of multi-byte UTF-8 and `%2F`.

`server::register_resource_template` fails closed with `sdk_errc::invalid_schema` (without mutating the registry) when a template:

- lacks a fixed RFC 3986 scheme prefix,
- contains malformed `{...}` expression syntax or invalid variable names,
- repeats a variable name in the same template,
- places adjacent expressions with no literal separator (`{a}{b}`), or
- uses Level 4 modifiers (`*` explode or `:N` prefix length), which do not invert uniquely to `std::map<std::string, std::string>`.

Hard anti-ReDoS bounds cap template length at `4,096` bytes, expression/variable count at `32`, and candidate URI length at `8,192` bytes. Worst-case matching runs in $O(N \cdot M)$ time and $O(N)$ memory with zero backtracking regex. Verification pairs a seeded differential oracle (`>= 500` generated cases asserting `match(tpl, expand(tpl, vars)) == vars`) with a `< 5 ms` Debug-build time gate on adversarial `8,192`-byte URIs.

| Option | Trade-off | Outcome |
|---|---|---|
| Custom deterministic $O(N \cdot M)$ Level 1–3 scalar engine with fail-closed registration checks | Immune to ReDoS; exact inverse mapping to `std::map<std::string, std::string>`; covers standard MCP path, fragment, and query templates | Accepted |
| Compile templates to `std::regex` or `SRELL` patterns | Backtracking DoS risk on hostile URIs; awkward impedance mismatch between regex groups and RFC 6570 operators | Rejected |
| Support Level 1–2 only (`{var}`, `{+var}`, `{#var}`) | Drops common `{/segment}` and `{?a,b}` resource templates used by MCP hosts | Rejected |
| Accept `{a}{b}` or Level 4 modifiers (`*`, `:N`) via greedy heuristics | Ambiguous splits and non-invertible scalar maps break deterministic handler dispatch | Rejected |

### Decision 3: Multi-host interoperability exit gate

`@modelcontextprotocol/client` `2.4.0` (Node `v24.22.1`, `tests/interop/run-client.mjs` and `tests/interop/harness.test.mjs`) remains the primary automated baseline. To verify interoperability beyond a single client without misrepresenting shared-SDK lineage (Constitution §5), `v0.5.0` adds two host/client tracks:

1. **MCP Inspector `2.12.0`** (`tests/interop/inspector-config.mjs`): verifies host-facing discovery and metadata rendering. Documentation explicitly discloses that Inspector `2.12.0` shares the TypeScript MCP SDK lineage with `@modelcontextprotocol/client` `2.4.0`.
2. **Official Python MCP SDK (`mcp`)**: exercises a separate language runtime, JSON-RPC framer, and protocol codec headlessly on Linux and Windows.

Both runs store sanitized transcripts under `docs/verification/evidence/v0.5.0-*.json` (scrubbed of local secrets or sensitive host paths), publish SHA-256 checksums, compiler/stdlib/OS/host versions, and negotiated revision `2025-11-25` in `docs/verification/v0.5.0.md`, and run automated positive and negative checker scripts.

| Option | Trade-off | Outcome |
|---|---|---|
| `@modelcontextprotocol/client` `2.4.0` + Inspector `2.12.0` (lineage disclosed) + Official Python MCP SDK (`mcp`) | Automatable on Linux and Windows; genuine cross-language codec independence; complies with Constitution §5 | Accepted |
| Claim `@modelcontextprotocol/client` `2.4.0` + Inspector `2.12.0` alone as two independent codecs | Hides shared TypeScript SDK lineage; misses cross-language framing or schema divergences | Rejected |
| Depend on manual desktop GUI hosts alone for CI exit | Non-reproducible in headless CI across Linux and Windows | Rejected |

### Decision 4: Place `InitializeResult.instructions` on `server_options.instructions`

[protocol.hpp](../../include/synapse/protocol.hpp) defines `synapse::server_info` to mirror MCP `Implementation` 1-to-1: `name`, `version`, `title`, `description`, `websiteUrl`, and `icons` (default `name = "synapse-mcp-server"`, `version = "0.5.0"`). `InitializeResult.instructions` lives on [server_options.hpp](../../include/synapse/server_options.hpp) as `std::optional<std::string> instructions = std::nullopt;`.

| Option | Trade-off | Outcome |
|---|---|---|
| `server_options.instructions` separate from `server_info` | Preserves 1-to-1 `to_json` / `from_json` parity between `server_info` and MCP `Implementation`; emits `instructions` at `InitializeResult` root | Accepted |
| Embed `instructions` inside `server_info` | Breaks `Implementation` schema symmetry and forces serializer special-casing to hoist one field out of `serverInfo` | Rejected |

## 2. Structured outputs and anti-bypass policy

`tool` adds `std::optional<schema> outputSchema = std::nullopt;` in [protocol.hpp](../../include/synapse/protocol.hpp), and `tool_result` adds `std::optional<nlohmann::json> structured_content = std::nullopt;` in [handlers.hpp](../../include/synapse/handlers.hpp).

1. **Registration compilation:** When `tool.outputSchema` is set, `register_tool(tool, tool_handler, const schema_catalog&)` requires it to be a JSON object with `"type": "object"` (and `"properties"` as a JSON object if present) and compiles an owned Draft 2020-12 validator (`ADR-003`, `ADR-004`) against the same `schema_catalog` used for `inputSchema`. Any schema error returns `sdk_errc::invalid_schema` without mutating the registry.
2. **Success validation:** When a tool handler returns a value (`std::expected` engaged) for a tool declaring `outputSchema`, `structured_content` must be engaged, must be a JSON object, and must pass `output_validator.validate(*structured_content)`. A missing, non-object, or schema-failing value fails closed to a sanitized tool execution failure (`isError: true`, text `"Tool output rejected"`, no `structuredContent`).
3. **Tool error bypass:** When a tool handler returns `std::unexpected(handler_error{...})`, the server skips `outputSchema` validation and returns `isError: true` with sanitized text and no `structuredContent`, preserving `ADR-002` tool error semantics.
4. **Backward-compatible text fallback:** When `structured_content` is valid and `tool_result.content` is empty, the server synthesizes one `text_content` block containing `structured_content->dump()` so text-only MCP clients still receive readable output per MCP `2025-11-25`.
5. **Anti-bypass output filtering:** `include/synapse/detail/content_codec.hpp` applies `server_policy` across both channels. Every object key and string value inside `structured_content` passes recursive `server_policy::valid_text` checks (valid UTF-8, no C0 controls except TAB/LF/CR, no DEL). When `server_options.filter_output` is installed, the serialized JSON string of `structured_content` passes `policy_.filter("tools/call", serialized, context)` alongside every text block in `content`. Any policy rejection fails closed to a sanitized `isError: true` tool failure with no `structuredContent`.

## 3. Rich content blocks, binary handling, MIME/icon validation, and metadata

`handlers.hpp` defines five `content_block` alternatives shared by `tools/call` and `prompts/get`:

```cpp
using content_block = std::variant<
    text_content,
    image_content,
    audio_content,
    resource_link,
    embedded_resource>;
```

| C++ type | Wire `"type"` | Key fields (locked in [handlers.hpp](../../include/synapse/handlers.hpp)) |
|---|---|---|
| `text_content` | `"text"` | `text`, optional `annotations` |
| `image_content` | `"image"` | raw `data` (`std::vector<std::byte>`), `mimeType` (`image/*`), optional `annotations` |
| `audio_content` | `"audio"` | raw `data` (`std::vector<std::byte>`), `mimeType` (`audio/*`), optional `annotations` |
| `resource_link` | `"resource_link"` | `uri`, `name`, optional `title`, `description`, `mimeType`, `size`, `annotations`, `icons` |
| `embedded_resource` | `"resource"` | `resource` (`resource_contents`), optional `annotations` |

`resource_contents` carries `uri`, optional `mimeType`, and `std::variant<std::string, std::vector<std::byte>> data = std::string{}` (encoding to wire `"text"` or Base64 `"blob"`). `resource_result` holds `std::vector<resource_contents> contents`, allowing `resources/read` to return multiple text or blob items. `prompt_result` holds `std::vector<prompt_message> messages` and optional `description`, where each `prompt_message` pairs `prompt_role role` with a `content_block`.

### Binary bounds and codec rules

- Handlers pass binary data as raw `std::vector<std::byte>` to avoid double-encoding bugs. `detail/base64.hpp` provides strict RFC 4648 Base64 encoding and decoding for callers that ingest Base64 strings.
- `content_codec.hpp` checks `raw.size() <= server_options.max_binary_content_bytes` (default `524'288` bytes = 512 KiB raw, ~683 KiB Base64) **before** allocating or encoding Base64. Oversized payloads reject before heap amplification, and the final JSON response still checks `stdio_options.max_frame_bytes` (`1'048'576` bytes).
- `start()` rejects `max_binary_content_bytes == 0` or `max_icon_data_bytes == 0` with `sdk_errc::invalid_state`.

### MIME, icon `src`, and annotation validation

- **MIME (`detail/mime.hpp`):** Validates RFC 2045/6838 `type/subtype` tokens (supporting structured suffixes such as `+xml`, vendor subtypes `vnd.*`, and safe parameters such as `; charset=utf-8`) while rejecting empty values, duplicate slashes, control characters, and malformed parameters. `image_content` requires `image/*`; `audio_content` requires `audio/*`.
- **Icons (`struct icon`):** `src`, optional `mimeType`, `sizes`, optional `theme` (`icon_theme::light` or `icon_theme::dark`). `src` allows only `https:`, `http:`, and `data:image/<subtype>;base64,<payload>` whose decoded byte length is `<= server_options.max_icon_data_bytes` (default `65'536` bytes = 64 KiB). `javascript:`, `file:`, non-image `data:` URIs (such as `data:text/html,...`), control characters, and invalid Base64 fail validation. `sizes` entries accept `<width>x<height>` or `"any"`.
- **Annotations and descriptors:** `content_annotations` (`audience` of `std::vector<role>`, finite `priority` in `[0.0, 1.0]`, ISO-8601 `lastModified`) attaches to content blocks, `resource`, and `resource_template`. `tool_annotations` (`title`, `readOnlyHint`, `destructiveHint`, `idempotentHint`, `openWorldHint`) attaches to `tool`. All descriptor `to_json` functions omit unset optionals and empty optional arrays.

## 4. One-shot `request_context` v2 design

To prevent repeated handler signature breaks across `v0.5.0`, `v0.6.0`, and `v0.7.0`, [handlers.hpp](../../include/synapse/handlers.hpp) locks `request_context` v2 in one step:

```cpp
using progress_token = std::variant<std::string, std::int64_t, std::uint64_t>;

enum class log_level {
    debug, info, notice, warning, error, critical, alert, emergency
};

struct request_context {
    json_rpc_id id;
    std::stop_token stop;
    std::optional<progress_token> progress = std::nullopt;
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt;
    detail::request_sink_handle sinks = detail::request_sink_handle::inactive();

    [[nodiscard]] bool stop_requested() const noexcept;
    [[nodiscard]] bool has_progress_token() const noexcept;
    [[nodiscard]] bool can_report_progress() const noexcept;
    [[nodiscard]] bool can_log() const noexcept;
    [[nodiscard]] bool report_progress(double value,
                                       std::optional<double> total = std::nullopt,
                                       std::string_view message = {}) const noexcept;
    [[nodiscard]] bool log(log_level level, std::string_view logger,
                           const nlohmann::json& data) const noexcept;
};
```

- **Progress token parsing (`v0.5.0`):** When a request carries `params._meta.progressToken`, the server validates that the value is a string or integer (`std::int64_t` / `std::uint64_t`) and populates `request_context.progress`. Booleans, floating-point numbers, `null`, arrays, or objects in `progressToken` fail with `-32602 Invalid params`.
- **Reserved slots with truthful `v0.5.0` behavior:** `deadline` stays `std::nullopt` in `v0.5.0` (populated by cooperative per-tool deadlines in `v0.7.0` / `ADR-008`). `sinks` is a non-owning `detail::request_sink_handle` pointing to an internal `detail::request_sinks` interface (`emit_progress`, `emit_log`, both `const noexcept`). Its pointer constructor is private to `friend class ::synapse::server`, preventing callers from forging raw sink pointers. In `v0.5.0`, `sinks` is `detail::request_sink_handle::inactive()`, so `can_report_progress()`, `can_log()`, `report_progress(...)`, and `log(...)` return `false` and emit no notifications. `v0.6.0` activates `sinks` for `notifications/progress` and `notifications/message` without changing handler signatures or `request_context` layout.
- **Lifetime contract:** `request_context` and its `sinks` handle remain valid only for the synchronous duration of the handler call (`ADR-002`). Aggregate initialization `request_context{id, stop}` remains valid.

## 5. Resource templates

`synapse::server` adds pre-`start()` template registration:

```cpp
using resource_template_handler = std::function<std::expected<resource_result, handler_error>(
    const std::string&, const std::map<std::string, std::string>&, const request_context&)>;

std::expected<void, sdk_error>
register_resource_template(resource_template descriptor, resource_template_handler handler);
```

- **Registration validation:** Calls after `start()` return `sdk_errc::invalid_state`. Invalid `uriTemplate` syntax, missing RFC 3986 scheme, duplicate variables, `{a}{b}` adjacency, Level 4 modifiers, duplicate registered `uriTemplate`, null handler, or invalid descriptor metadata/icons/MIME return `sdk_errc::invalid_schema` without mutating the registry.
- **`resources/templates/list`:** Returns registered `resource_template` entries sorted lexicographically by `uriTemplate` (matching `tools/list`, `resources/list`, and `prompts/list`), subject to static pagination.
- **`resources/read` dispatch order:**
  1. Validate the requested URI with `detail::valid_resource_uri` (`-32602` on malformed URI).
  2. Look up exact static `resources_` match first.
  3. If unmatched, test registered `resource_templates_` in registration order and dispatch the first match to its `resource_template_handler(uri, variables, context)`.
  4. If no static resource or template matches, return JSON-RPC `-32002` (Resource not found).
- **Capability advertisement:** `InitializeResult.capabilities.resources` is advertised as `{}` whenever `!resources_.empty() || !resource_templates_.empty()`, including template-only servers.

## 6. Completion (`completion/complete`)

[handlers.hpp](../../include/synapse/handlers.hpp) defines the completion types:

- `enum class completion_ref_kind { prompt, resource_template };`
- `struct completion_request { completion_ref_kind kind; std::string target; std::string argument_name; std::string argument_value; std::map<std::string, std::string> context_arguments = {}; };`
- `struct completion_result { std::vector<std::string> values = {}; std::optional<std::size_t> total = std::nullopt; std::optional<bool> has_more = std::nullopt; };`
- `using completion_handler = std::function<std::expected<completion_result, handler_error>(const completion_request&, const request_context&)>;`

`synapse::server` exposes three pre-`start()` registration overloads (all returning `std::expected<void, sdk_error>` and failing with `sdk_errc::invalid_state` after `start()`):

1. `register_prompt_completion(std::string prompt_name, completion_handler handler)`
2. `register_resource_template_completion(std::string uri_template, completion_handler handler)`
3. `register_completion(completion_handler fallback_handler)`

Target-specific handlers take precedence over the fallback handler; duplicate target registrations fail without mutating the registry.

- **Capability advertisement:** `InitializeResult.capabilities.completions` is advertised as `{}` if and only if at least one completion handler is registered. With zero completers registered, `completion/complete` returns `-32601 Method not found`.
- **Request validation (`-32602 Invalid params`):**
  - `ref.type == "ref/prompt"`: `ref.name` must identify a registered prompt and `argument.name` must match a declared argument of that prompt.
  - `ref.type == "ref/resource"`: `ref.uri` must identify a registered `resource_template.uriTemplate` and `argument.name` must match a declared variable of that template.
  - `argument.value` must be a string; optional `context.arguments` must be a JSON object whose values are all strings.
- **Output validation (`-32603 Internal error` on violation):** `values.size() <= 100`; when `total` is present, `*total >= values.size()`; every value passes `policy_.filter("completion/complete", value, context)`.

## 7. Static pagination

Static pagination operates over the frozen lexicographic orderings of `tools/list`, `resources/list`, `resources/templates/list`, and `prompts/list`.

### Binary cursor layout (`include/synapse/detail/pagination.hpp`)

Each opaque cursor encodes a fixed 24-byte big-endian record into 32 unpadded RFC 4648 Base64URL characters:

| Byte range | Field | Value / invariant |
|---|---|---|
| `0..1` | `magic` | ASCII `'S'`, `'C'` (`0x53`, `0x43`) |
| `2` | `version` | `1` |
| `3` | `method_tag` | `1` (`tools/list`), `2` (`resources/list`), `3` (`resources/templates/list`), `4` (`prompts/list`) |
| `4..11` | `generation_be64` | Big-endian `uint64_t`; fixed to `0` for `v0.5.0` frozen registries (tracks snapshot generation in `v0.6.0`) |
| `12..19` | `offset_be64` | Big-endian `uint64_t` next-page start offset (`>= 1`) |
| `20..23` | `crc32_be32` | Big-endian IEEE CRC32 over bytes `0..19` |

### Behavior and error rules

- `server_options.list_page_size = std::nullopt` (default) preserves `v0.4.0` single-page behavior: all items return in one response with no `nextCursor`, and any supplied `cursor` returns `-32602 Invalid params`.
- `list_page_size == 0` fails at `start()` with `sdk_errc::invalid_state`.
- When `list_page_size >= 1`, the server slices `[offset, min(offset + page_size, total))` and emits `nextCursor` iff `offset + page_size < total`.
- Any cursor that is not a 32-character canonical Base64URL string, fails magic/version/CRC32 checks, carries a mismatched `method_tag` (cross-method replay), has `generation != 0`, has `offset == 0`, or has `offset >= total` returns `-32602 Invalid params`.

## 8. Shift-left security and fuzzing expansion

Per Roadmap invariant #4 and `ADR-005` §6, `v0.5.0` expands parser fuzzing from three to five production-seam targets with zero duplicated parser code:

| Target | Production header seam | Fuzz harness | Corpus directory |
|---|---|---|---|
| `stdio_framing` | `include/synapse/detail/stdio_framer.hpp` | `tests/fuzz/fuzz_stdio_framing.cpp` | `tests/fuzz/corpus/stdio_framing/` |
| `message_decoder` | `include/synapse/detail/message_decoder.hpp` | `tests/fuzz/fuzz_message_decoder.cpp` | `tests/fuzz/corpus/message_decoder/` |
| `uri_validator` | `include/synapse/detail/uri.hpp` | `tests/fuzz/fuzz_uri_validator.cpp` | `tests/fuzz/corpus/uri_validator/` |
| `uri_template` *(new)* | `include/synapse/detail/uri_template.hpp` | `tests/fuzz/fuzz_uri_template.cpp` | `tests/fuzz/corpus/uri_template/` |
| `cursor_codec` *(new)* | `include/synapse/detail/pagination.hpp` | `tests/fuzz/fuzz_cursor_codec.cpp` | `tests/fuzz/corpus/cursor_codec/` |

- **Portable CTest corpus replay:** `tests/fuzz/CMakeLists.txt` registers all five `synapse.fuzz.replay.*` tests across Linux GCC, Linux Clang, and Windows MSVC in Debug and Release.
- **PR libFuzzer smoke and static analysis:** `.github/workflows/ci.yml` (`Linux Clang 19`) runs seed replay plus `5 x 30s` `libFuzzer` + ASan/UBSan smoke runs and extends `clang-tidy-19 --warnings-as-errors=*` across all new detail headers.
- **Nightly deep fuzzing:** `.github/workflows/fuzz-nightly.yml` runs `5 x 600s` scheduled deep fuzzing with crash artifact retention on failure, preserving `permissions: contents: read`, SHA-pinned actions, and zero SkillSpector `PE5` workflow findings.

## 9. Era mapping (`2025-11-25` stateful to `2026-07-28` stateless in `v0.9.0`)

Per Roadmap invariant #6, every feature added in `v0.5.0` records its stateless mapping for `v0.9.0` (`ADR-010`):

| `v0.5.0` feature | `2025-11-25` stateful session behavior | `2026-07-28` stateless mapping (`v0.9.0`) |
|---|---|---|
| `outputSchema`, `structuredContent`, 5 `content_block` types, `blob`, `icons`, annotations, `instructions` | Declared in `initialize` and `*/list`; carried in `tools/call`, `resources/read`, and `prompts/get` | Stateless data schemas; map 1-to-1 to `server/discover` and self-describing requests with no session state |
| `request_context` v2 (`id`, `stop`, `progress`, `deadline`, `sinks`) | Captures `_meta.progressToken`; `sinks` inactive until `v0.6.0`, `deadline` populated in `v0.7.0` | Extends to carry per-request `2026-07-28` `_meta` fields without breaking handler signatures |
| RFC 6570 URI templates and `completion/complete` | Matches templates and computes completions over the frozen static registry | 100% stateless evaluation; identical matcher and validation logic under `2026-07-28` |
| Static pagination cursor (`magic`, `ver`, `method_tag`, `generation`, `offset`, `crc32`) | Self-contained 24-byte token (`generation = 0`); requires no server-side cursor table | Directly stateless for `2026-07-28` (`v0.9.0`) and forward-compatible with snapshot generation invalidation in `v0.6.0` (`ADR-007`) |

## 10. Consequences and exit criteria

### Scope limits (Constitution §5)

`v0.5.0` makes explicit non-claims for deferred capabilities:

- **No server-to-client notifications:** `notifications/progress`, `notifications/message`, `notifications/*/list_changed`, `logging/setLevel`, and `resources/subscribe` are not implemented (`v0.6.0` / `ADR-007`). `request_context::report_progress` and `request_context::log` return `false`.
- **No dynamic registry mutation:** Registration remains frozen at `start()` (`ADR-002`).
- **No executor or concurrency changes:** The single owned application worker (`detail::owned_executor`) remains unchanged; `manual_executor`, thread pools, per-tool deadlines, and benchmarked hot-path optimizations belong to `v0.7.0` (`ADR-008`).
- **No `2026-07-28` negotiation or HTTP transport:** Deferred to `v0.9.0` (`ADR-010`) and `v0.10.0` (`ADR-011`); deprecated experimental v0.2 headers remain untouched in the source tree until `v0.11.0` (`ADR-005` §4).

### Exit criteria

Completion of `v0.5.0` requires verifiable evidence for all six gates:

1. **API and structural invariants:** All new public types satisfy `std::is_aggregate_v`, [server.hpp](../../include/synapse/server.hpp) remains under `750` lines, core `synapse::mcp` adds zero third-party dependencies, and the Draft 2020-12 schema qualification suite passes `1,302/1,302` (`0` skips).
2. **Algorithmic and unit coverage:** Passing unit suites for Base64/Base64URL, MIME/icon/ISO-8601 validation, RFC 6570 seeded differential oracle (`>= 500` cases) plus `< 5 ms` Debug anti-ReDoS gate on `8,192`-byte inputs, `outputSchema`/`structuredContent` anti-bypass policy filtering, 5 `content_block` types, binary limits, `request_context` v2, resource templates, completion, and pagination.
3. **Matrix, packaging, and offline parity:** Passing Debug, Release (`-O2 -Wall -Wextra -Wpedantic`, zero warnings), ASan+UBSan, TSan, relocatable `find_package(synapse_mcp CONFIG REQUIRED)` consumer (exercising `outputSchema`, `resource_template`, `completion`, and `request_context` v2), air-gapped `--network none` offline + tamper rejection, and deterministic SPDX 2.3 / CycloneDX 1.5 SBOM validation for `0.5.0`.
4. **Shift-left security gates:** Passing `5/5` `synapse.fuzz.replay.*` CTests across the matrix, `5 x 30s` PR `libFuzzer` smoke runs and `clang-tidy-19 --warnings-as-errors=*` on `Linux Clang 19`, `5 x 600s` nightly workflow configuration, and zero new SkillSpector findings under `.github/workflows/`.
5. **Multi-host interoperability evidence:** Passing transcripts recorded in `docs/verification/v0.5.0.md` with SHA-256 checksums across `@modelcontextprotocol/client` `2.4.0`, MCP Inspector `2.12.0` (shared TS SDK lineage disclosed), and Official Python MCP SDK (`mcp`, independent codec), verified by automated positive and negative checker scripts.
6. **Hosted CI and ledger closeout:** All hosted GitHub Actions CI jobs green on the release commit, plus updated `docs/releases/v0.5.0.md` and [ROADMAP](../../ROADMAP.md).

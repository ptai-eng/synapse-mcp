# ADR-005: CMake packaging, offline provenance, platform matrix, shift-left security and compatibility policies

- Status: Accepted for v0.4.0 implementation; verification evidence pending Phase 2 and hosted CI
- Date: 2026-12-26
- Applies to: Synapse MCP v0.4.0 and subsequent `0.x` releases until superseded
- Related: [ADR-001](0001-product-and-protocol.md), [ADR-002](0002-runtime-ownership.md), [ADR-003](0003-schema-validation.md), [ADR-004](0004-schema-qualification-corrections.md), [constitution](../../.specify/memory/constitution.md), [ROADMAP](../../ROADMAP.md)

## Decision

Synapse MCP `v0.4.0` establishes installable CMake packaging, air-gapped dependency qualification, an expanded compiler and Release matrix with a probe-gated macOS path, shift-left security automation, public `schema_catalog` registration, and durable deprecation and ODR policies.

1. **CMake Packaging & Install Surface:** Provide relocatable `find_package(synapse_mcp CONFIG REQUIRED)` exporting `synapse::mcp`, alongside `FetchContent` and `add_subdirectory`. Use `SameMinorVersion` compatibility during `0.x`. Exclude deprecated experimental v0.2 headers from installed prefixes. Export qualified `nlohmann/json`, patched `jsoncons`, and `SRELL` headers under isolated install paths so installed consumers build standalone without network access.
2. **Offline / Air-gapped Dependency Provenance & Notices:** Support explicit local source overrides (`SYNAPSE_OFFLINE_DEPS_DIR`, `SYNAPSE_*_LOCAL_SOURCE`) that copy or fetch into the build tree without mutating read-only inputs while preserving every ADR-003 and ADR-004 commit, clean-tree, and SHA-256 preimage/postimage check. Automatically assemble and install `share/licenses/synapse_mcp/THIRD_PARTY_NOTICES.txt`.
3. **Minimum Supported Compilers & Platform Matrix:** Support Linux GCC `>= 14.4` (`libstdc++`), Linux Clang `>= 19` (`clang++-19` with `libstdc++`), and Windows MSVC `>= VS 2022 14.44` (`v143`, Windows SDK `10.0.26100.0`) in both Debug and Release. Gate macOS AppleClang behind `cmake/ProbeAppleClangCpp23.cmake` (`<stop_token>` and `<expected>`); claim AppleClang support only when that CI probe and downstream verification pass.
4. **Deprecation Policy:** Retain any public API marked `[[deprecated]]` in the source tree for at least one full minor release before removal.
5. **Single-ODR-Domain Policy:** Operate `synapse::mcp` strictly within a single ODR domain per binary or shared-object boundary. Reject versioned `inline namespace v0_x` half-measures; defer multi-plugin and cross-language ABI isolation to `synapse_c` in `v1.2.0`.
6. **Shift-Left Security Baseline:** Ship libFuzzer harnesses and portable CTest corpus replay drivers over production parser seams (`stdio_framing`, `message_decoder`, `uri_validator`), enforce `.clang-tidy` with `clang-tidy-19` in CI, run scheduled deep fuzzing, and emit deterministic SPDX 2.3 and CycloneDX 1.5 SBOMs from pinned manifests.
7. **Public `schema_catalog` Ergonomics:** Expose `synapse::schema_catalog` and `server::register_tool(tool, tool_handler, const schema_catalog&)`, compiling an owned immutable validator snapshot at registration time.

## 1. CMake packaging and install surface

`CMakeLists.txt` exposes two top-level configuration options in addition to existing example and test toggles:

- `SYNAPSE_MCP_INSTALL` (defaults to `ON` when `synapse_mcp` is the top-level project, `OFF` when consumed via `add_subdirectory` or `FetchContent`).
- `SYNAPSE_MCP_BUILD_FUZZERS` (defaults to `OFF`; requires Clang and builds libFuzzer executables).

All three CMake integration paths remain supported and verified:

| Consumption mode | Exported target | Contract |
|---|---|---|
| `find_package(synapse_mcp CONFIG REQUIRED)` | `synapse::mcp` | Relocatable installed prefix; `synapse_mcpConfig.cmake` calls `find_dependency(Threads)` and imports `synapse_mcpTargets.cmake`; works after the SDK build tree is deleted and with zero network access |
| `FetchContent_Declare` / `FetchContent_MakeAvailable` | `synapse::mcp` | Defaults examples, tests, and install rules `OFF`; does not mutate parent `CMAKE_CXX_STANDARD` |
| `add_subdirectory` | `synapse::mcp` | Preserves existing header-only parent isolation and rejects unqualified parent `nlohmann_json` or `jsoncons` targets |

Version matching uses `write_basic_package_version_file(... COMPATIBILITY SameMinorVersion)` throughout `0.x` because `0.x` minors may make bounded API adjustments documented in ADRs. `SameMajorVersion` SemVer 2.0 compatibility begins at `v1.0.0`.

Installed headers include `include/synapse/*.hpp` and `include/synapse/detail/*.hpp`, excluding the three deprecated experimental v0.2 headers:

- `include/synapse/client.hpp`
- `include/synapse/process_transport.hpp`
- `include/synapse/sse_transport.hpp`

Install-tree verification must assert that none of those three files exist under the install prefix.

Transitive header-only dependencies export alongside `synapse::mcp` in the same package export set:

- `synapse_nlohmann_json` (`nlohmann/json` 3.11.3) installs under `${CMAKE_INSTALL_INCLUDEDIR}/nlohmann/json.hpp`.
- Qualified patched `jsoncons` (`v1.10.0`, ADR-004 seven-header correction) installs under `${CMAKE_INSTALL_INCLUDEDIR}/synapse_deps/jsoncons` with `SYSTEM INTERFACE` include visibility.
- Qualified `SRELL` (`2026.07`) installs under `${CMAKE_INSTALL_INCLUDEDIR}/synapse_deps/srell` with `SYSTEM INTERFACE` include visibility.

Isolating qualified `jsoncons` and `SRELL` under `synapse_deps/` prevents installed prefixes from overwriting or colliding with an unrelated system copy in `<prefix>/include` while guaranteeing that installed consumers compile against the exact verified headers.

## 2. Offline dependency provenance and third-party notices

Air-gapped environments need deterministic builds under `--network none` without weakening [ADR-003](0003-schema-validation.md) or [ADR-004](0004-schema-qualification-corrections.md).

`FETCHCONTENT_SOURCE_DIR_SYNAPSE_JSONCONS` and `FETCHCONTENT_SOURCE_DIR_SYNAPSE_SRELL` remain **explicitly rejected**. Those generic CMake override hooks bypass Synapse's fetch/checkout discipline and continue failing closed in `cmake/TestParentDependencies.cmake`.

Instead, Synapse defines explicit offline input variables:

| Variable | Purpose |
|---|---|
| `SYNAPSE_OFFLINE_DEPS_DIR` | Optional directory root auto-resolving `jsoncons` / `jsoncons.bundle`, `srell` / `srell.bundle`, `catch2` / `catch2.tar.gz`, and `json-schema-test-suite` / `json-schema-test-suite.bundle` |
| `SYNAPSE_JSONCONS_LOCAL_SOURCE` | Local Git repository, bare mirror, or `.bundle` supplying `jsoncons` commit `9e57e421285422d7aeeb5aa7dc839f6a19121ee6` |
| `SYNAPSE_SRELL_LOCAL_SOURCE` | Local Git repository, bare mirror, or `.bundle` supplying `SRELL` commit `f57d6162c7c22844727a1fb42c1d15abe0dfb0d7` |
| `SYNAPSE_CATCH2_LOCAL_SOURCE` | Optional local archive or directory for Catch2 `3.4.0` when `SYNAPSE_MCP_BUILD_TESTS=ON` |
| `SYNAPSE_SCHEMA_TEST_SUITE_LOCAL_SOURCE` | Optional local Git repository, bare mirror, or `.bundle` for JSON Schema Test Suite commit `89e83a74014617ffbe79a56d83d14d054cd11417` when `SYNAPSE_MCP_BUILD_TESTS=ON` |

Invariants for offline qualification:

1. **Read-only inputs:** Build steps fetch or unpack from the caller's local mirror into `${CMAKE_BINARY_DIR}/_deps/...`. Synapse never mutates `SYNAPSE_OFFLINE_DEPS_DIR` or any `SYNAPSE_*_LOCAL_SOURCE` directory, so inputs mount cleanly as `:ro`.
2. **Fail-closed fallback prohibition:** If an offline variable is supplied and the path is missing, unreadable, or fails verification, configuration terminates with `FATAL_ERROR`. Synapse never silently falls back to the network.
3. **Full ADR-003/ADR-004 provenance:** Offline checkouts execute the exact same commit check, Git index/cleanliness check, seven-file jsoncons SHA-256 preimage/postimage verification, and four-file SRELL SHA-256 verification. Any single-byte tamper fails closed.

Notice assembly (`cmake/ThirdPartyNotices.cmake`) automatically constructs `THIRD_PARTY_NOTICES.txt` from the verified source and build-tree files:

- Synapse MCP `LICENSE` (MIT)
- `nlohmann/json` 3.11.3 MIT notice from `include/nlohmann/json.hpp`
- `jsoncons` v1.10.0 BSL-1.0 `LICENSE` from the qualified checkout
- `SRELL` 2026.07 BSD-2-Clause `srell-src/license.txt` and generated Unicode copyright/terms notices from qualified SRELL headers

Notice generation fails closed if any required license or notice block is absent. `cmake --install` installs `THIRD_PARTY_NOTICES.txt` and individual upstream license files into `${CMAKE_INSTALL_DATADIR}/licenses/synapse_mcp/` (by default `share/licenses/synapse_mcp/THIRD_PARTY_NOTICES.txt`).

## 3. Minimum supported compilers and platform matrix

Per Constitution §2 and §5, every claimed compiler and configuration must compile C++23 (`<expected>`, `<stop_token>`) and pass automated CI verification. Minimum build-system floor remains `CMake >= 3.20`.

| Platform | Compiler floor | Standard library | Verified configurations | Support status |
|---|---|---|---|---|
| Linux (`x86_64`) | GCC `>= 14.4` (CI pinned: `gcc:14.4.0`) | `libstdc++` | Debug, Release (`-O2`), ASan+UBSan, TSan (narrow seccomp), `find_package`, `FetchContent`, `add_subdirectory` | Supported |
| Linux (`x86_64`) | Clang `>= 19` (CI pinned: `clang++-19` on `ubuntu-24.04`) | `libstdc++` (`libstdc++-14-dev`) | Debug, Release (`-O2`), `clang-tidy-19`, `libFuzzer` + ASan/UBSan, Docker `--network none` offline build, SBOM validation | Supported |
| Windows (`x64`) | MSVC `>= VS 2022 14.44` (`v143`, Windows SDK `10.0.26100.0`) | Microsoft STL | Debug, Release (`/O2`), `find_package`, `FetchContent`, `add_subdirectory` | Supported |
| macOS (`arm64` / `x86_64`) | AppleClang (`macos-15` runner) | Apple `libc++` | Capability probe (`cmake/ProbeAppleClangCpp23.cmake`) for `<stop_token>` and `<expected>`; Debug, Release, and `find_package` run only when the probe passes | Probe-gated (unclaimed until probe + tests pass) |

`cmake/Sanitizers.cmake` accepts both `GNU` and `Clang` on Linux while retaining its fail-closed `std::thread` runtime probe. Linux Clang sets its floor at Clang 19 with `libstdc++-14-dev` because GCC 14 `libstdc++` gates `<expected>` on `__cpp_concepts >= 202002L`, which Clang 19 satisfies while Clang 18 reports `201907L` (verified directly on hosted `ubuntu-24.04` CI run `51903693492`).

AppleClang historically omitted `<stop_token>` from standard `libc++` builds without `-fexperimental-library`. Synapse does not silently enable `-fexperimental-library` or claim macOS compatibility by assumption. The `macOS AppleClang / C++23 Probe` workflow job runs `cmake -P cmake/ProbeAppleClangCpp23.cmake`, publishes exact compiler/SDK evidence (`APPLECLANG_PROBE=SUPPORTED` or `APPLECLANG_PROBE=UNSUPPORTED`), and runs the full Debug, Release, and `find_package` consumer gates only when the probe succeeds.

## 4. Deprecation policy

Public headers, types, functions, CMake options, and targets marked `[[deprecated]]` (or formally deprecated in release notes) remain in the repository for **at least one full minor release** before removal.

- **Patch releases (`0.x.y`):** zero new deprecations and zero removals.
- **Minor releases (`0.4.0` to `0.10.0`):** new deprecations must state the replacement path and earliest removal version in the accompanying ADR and release notes.
- **Pre-1.0 freeze (`v0.11.0`):** removes only items deprecated at least one minor release earlier.

Concrete schedule for experimental v0.2 surfaces (`client.hpp`, `process_transport.hpp`, `sse_transport.hpp`, `examples/simple_client.cpp`):

1. `v0.3.1`: annotated with `[[deprecated]]`; `simple_client` moved behind `SYNAPSE_MCP_BUILD_EXPERIMENTAL_EXAMPLES` (default `OFF`).
2. `v0.4.0`: excluded from `cmake --install` prefixes so installed consumers do not acquire deprecated experimental headers.
3. `v0.11.0`: deleted from the repository.

## 5. Single-ODR-domain policy

`synapse::mcp` is a header-only C++23 library operating strictly in a **single ODR domain** per executable or shared-object boundary. Every translation unit linked into the same ODR domain must compile against the same Synapse version, compatible C++23 standard library ABI, and the same qualified `nlohmann/json`, `jsoncons`, and `SRELL` headers.

### Why `inline namespace v0_x` is rejected

| Option | Trade-off | Outcome |
|---|---|---|
| Single-ODR-domain header-only C++ core + C ABI (`synapse_c`) in `v1.2.0` | Honest boundary; zero false ABI promises; clean symbol names and forward compatibility | Accepted |
| Versioned `inline namespace v0_x` around `namespace synapse` | Cannot isolate `nlohmann::json` (part of public signatures), `jsoncons`, `SRELL`, or STL ABI types across plugins; breaks forward declarations and adds mangled-name churn while leaving the real ODR hazard intact | Rejected |

Because `nlohmann::json` appears directly in public handler signatures (`tool_handler`, `protocol.hpp`) and standard-library types (`std::expected`, `std::function`, `std::string`) cross every API call, wrapping `synapse::` in an inline version namespace creates a false promise of side-by-side binary coexistence. Multi-plugin isolation and cross-language embedding (C, Rust, Zig) belong behind a strict C ABI boundary (`synapse_c`), explicitly deferred to `v1.2.0`.

## 6. Shift-left security baseline

Every parser handling untrusted host or wire input pairs with fuzzing in the version that introduces or hardens it:

- **Production parser seams:** `detail::stdio_framer` (`include/synapse/detail/stdio_framer.hpp`), `detail::decode_message` (`include/synapse/detail/message_decoder.hpp`), and `detail::valid_resource_uri` (`include/synapse/detail/uri.hpp`) are exercised directly by both production code and fuzz harnesses with zero duplicated parser logic.
- **Portable corpus replay (all compilers/OSes):** `tests/fuzz/CMakeLists.txt` always builds deterministic corpus replay executables registered as CTests `synapse.fuzz.replay.stdio_framing`, `synapse.fuzz.replay.message_decoder`, and `synapse.fuzz.replay.uri_validator` over `tests/fuzz/corpus/{stdio_framing,message_decoder,uri_validator}`.
- **libFuzzer harnesses (Linux Clang):** When `-DSYNAPSE_MCP_BUILD_FUZZERS=ON` is configured with Clang, `tests/fuzz/CMakeLists.txt` builds `synapse_fuzz_stdio_framing`, `synapse_fuzz_message_decoder`, and `synapse_fuzz_uri_validator` with `-fsanitize=fuzzer,address,undefined`. Non-Clang compilers fail closed when `SYNAPSE_MCP_BUILD_FUZZERS=ON`.
- **CI cadence:** PR and `master` CI runs portable corpus replay across the full matrix plus libFuzzer seed replay and a 30-second smoke run per target on `Linux Clang 19`. Scheduled deep fuzzing (default 600s/target, configurable via `workflow_dispatch`) runs in `.github/workflows/fuzz-nightly.yml` and retains crash artifacts on failure.
- **Static analysis:** Repository-root `.clang-tidy` enables high-signal `bugprone-*`, `clang-analyzer-*`, `performance-*`, and selected `modernize-*`/`readability-*` checks scoped via `HeaderFilterRegex` to `include/synapse/.*\.hpp$` (excluding `include/nlohmann/` and `_deps/`). `Linux Clang 19` CI runs `clang-tidy-19 --warnings-as-errors=*` against generated `compile_commands.json`.
- **Deterministic SBOM generation:** `scripts/generate_sbom.py` uses Python 3 standard library modules only, reads version and commit pins directly from `CMakeLists.txt`, `include/nlohmann/json.hpp`, `cmake/ApplyJsonconsPatch.cmake`, `cmake/patches/JsonconsManifest.cmake`, `cmake/QualifySrell.cmake`, `cmake/patches/SrellManifest.cmake`, `cmake/SchemaTestSuite.cmake`, `tests/CMakeLists.txt`, `tests/interop/.node-version`, and `tests/interop/package-lock.json`, and fails closed if any expected pin is missing or inconsistent. It outputs reproducible SPDX 2.3 (`synapse-mcp-<ver>.spdx.json`) and CycloneDX 1.5 (`synapse-mcp-<ver>.cdx.json`) files using `SOURCE_DATE_EPOCH` or the Git commit timestamp, separates runtime header dependencies from dev-only test dependencies, and validates graph and pin integrity via `--validate`.
- **CI security invariants:** Both workflows maintain `permissions: contents: read`, SHA-pinned GitHub Actions, `persist-credentials: false`, digest-pinned container base images, narrow TSan seccomp (`.github/seccomp/tsan-personality.json` with `no-new-privileges:true` and `seccomp-verify`), and zero `seccomp=unconfined` or privileged container flags.

## 7. Public `schema_catalog` ergonomics and era mapping

`schema_catalog` (`std::map<std::string, nlohmann::json>`) is promoted from `synapse::detail` to public `namespace synapse` (retaining `synapse::detail::schema_catalog` as a compatibility alias). `synapse::server` adds:

```cpp
std::expected<void, sdk_error>
register_tool(tool descriptor, tool_handler handler, const schema_catalog& catalog);
```

The existing two-argument `register_tool(tool, tool_handler)` delegates to the three-argument overload with an empty catalog, preserving source compatibility.

- **Ownership and frozen-registry invariant:** `register_tool` validates and compiles an owned `detail::compiled_schema` snapshot before returning. Mutating or destroying the caller's `schema_catalog` after `register_tool` returns never affects registered tools. Attempting to register after `start()` fails cleanly with `sdk_errc::invalid_state` without mutating the registry.
- **Era mapping (`2026-07-28` stateless mode):** Schema catalogs resolve entirely at configuration time into self-contained compiled evaluators with zero session state and zero network access. This maps directly without modification to `2026-07-28` stateless `server/discover` and stateless `tools/call` validation planned for `v0.9.0`.

## Consequences and exit criteria

Implementing this ADR adds install rules, notice aggregation, offline mirrors, two new CI workflows/jobs, static analysis, fuzz harnesses, and SBOM tooling while keeping the core header-only C++23 surface small.

Completion requires passing evidence for:

1. Downstream `find_package(synapse_mcp CONFIG REQUIRED)`, `FetchContent`, and `add_subdirectory` consumer tests in both Debug and Release across Linux GCC, Linux Clang, and Windows MSVC (and macOS if the AppleClang probe passes).
2. Verified exclusion of `client.hpp`, `process_transport.hpp`, and `sse_transport.hpp` and presence of `THIRD_PARTY_NOTICES.txt` in installed prefixes.
3. True `--network none` offline configure, build, install, and `find_package` consumer execution against read-only local mirrors, plus negative single-byte tamper rejection.
4. Passing `synapse.fuzz.replay.*` on all platforms, 30s libFuzzer smoke runs and `clang-tidy-19` baseline on Linux Clang, deterministic SPDX 2.3 and CycloneDX 1.5 SBOM validation, and zero new real SkillSpector security findings under `.github/workflows/`.

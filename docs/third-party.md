# Third-party components

The [MIT license](../LICENSE) covers Synapse code. Dependencies retain their own licenses and notices. This inventory describes the source, offline build, and CMake install packaging contract introduced through [ADR-005](decisions/0005-packaging-platforms-security-policy.md); it does not relicense dependencies or publish prebuilt binary distributions.

## Core and transitive headers

| Component | Version / source identity | License and local source record |
|---|---|---|
| nlohmann/json | 3.11.3, checked-in header | MIT; copyright/SPDX notices in [json.hpp](../include/nlohmann/json.hpp). CMake uses this single source rather than downloading a second copy. Installed to `<prefix>/include/nlohmann/json.hpp`. |
| jsoncons | v1.10.0, `9e57e421285422d7aeeb5aa7dc839f6a19121ee6` | BSL-1.0; upstream `LICENSE`. [Dependency setup](../cmake/JsonconsDependency.cmake), [correction driver](../cmake/ApplyJsonconsPatch.cmake). Installed under isolated `<prefix>/include/synapse_deps/jsoncons`. |
| SRELL | 2026.07, `f57d6162c7c22844727a1fb42c1d15abe0dfb0d7` from `upa-url/srell` | BSD-2-Clause; `srell-src/license.txt` and header notices. Generated Unicode data carries Unicode copyright/terms notices; retain those too. [Dependency setup](../cmake/SrellDependency.cmake), [qualification](../cmake/QualifySrell.cmake). Installed under isolated `<prefix>/include/synapse_deps/srell`. |

Upstream license sources: [nlohmann/json MIT](https://github.com/nlohmann/json/blob/v3.11.3/LICENSE.MIT), [jsoncons BSL-1.0](https://github.com/danielaparker/jsoncons/blob/9e57e421285422d7aeeb5aa7dc839f6a19121ee6/LICENSE), [SRELL BSD-2-Clause](https://github.com/upa-url/srell/blob/f57d6162c7c22844727a1fb42c1d15abe0dfb0d7/srell-src/license.txt).

For source distributions, retain applicable copyright, permission, conditions, and disclaimer text. SRELL's BSD notice also requires reproduction in documentation/materials accompanying binary distributions. Preserve generated Unicode notices and follow their linked terms. A link in this inventory does not replace license text required in a distribution.

## Installed notices and SBOM

As of `v0.4.0`, `cmake --install` (`SYNAPSE_MCP_INSTALL=ON`, default `ON` when top-level) assembles and installs a combined notice bundle plus individual upstream license copies into `${CMAKE_INSTALL_DATADIR}/licenses/synapse_mcp/` (typically `share/licenses/synapse_mcp/THIRD_PARTY_NOTICES.txt`):

- Synapse MCP (`MIT`) from `LICENSE`
- `nlohmann/json` 3.11.3 (`MIT`) notice from `include/nlohmann/json.hpp`
- `jsoncons` v1.10.0 (`BSL-1.0`) from the qualified checkout `LICENSE`
- `SRELL` 2026.07 (`BSD-2-Clause`) from `srell-src/license.txt` and generated Unicode notices from qualified SRELL headers

Notice generation fails closed if any required license or notice text is absent.

Machine-readable SPDX 2.3 and CycloneDX 1.5 SBOMs can be generated deterministically from the pinned manifests with zero external Python packages:

```bash
python3 scripts/generate_sbom.py --source-dir . --output-dir build/sbom --format both --validate
```

Set `SOURCE_DATE_EPOCH` when generating from a non-Git release archive; otherwise the script uses the Git HEAD commit timestamp for byte-for-byte reproducibility. Core runtime header dependencies are separated from development-only test dependencies in both formats.

## Qualified jsoncons correction and offline qualification

[ADR-003](decisions/0003-schema-validation.md), [ADR-004](decisions/0004-schema-qualification-corrections.md), and [ADR-005](decisions/0005-packaging-platforms-security-policy.md) record the defect, qualification, offline provenance rules, and removal condition. The correction touches seven upstream headers in fetched build-tree sources. It preserves embedded-NUL string/key lengths, routes regex evaluation through SRELL's UTF-8 Unicode engine, and preserves dynamic-reference resource scope and query-bearing resource/dialect identity. It leaves tracked vendor headers and upstream notices intact.

The driver verifies the exact Git commit and frozen whole-file SHA-256 preimages/postimages. It accepts documented complete prior correction states for migration, reapplies only to known content, and rejects unknown or partial edits. Reconfiguration rechecks provenance. The build also checks SRELL source/header SHA-256 identities and rejects unqualified parent targets and `FETCHCONTENT_SOURCE_DIR_SYNAPSE_*` overrides.

For offline and air-gapped builds (`--network none`), pass local repositories, bare mirrors, or Git bundles through explicit Synapse CMake variables instead of generic FetchContent overrides:

- `SYNAPSE_OFFLINE_DEPS_DIR`: optional root directory auto-resolving `jsoncons` / `jsoncons.bundle`, `srell` / `srell.bundle`, `catch2` / `catch2.tar.gz`, and `json-schema-test-suite` / `json-schema-test-suite.bundle`.
- `SYNAPSE_JSONCONS_LOCAL_SOURCE`, `SYNAPSE_SRELL_LOCAL_SOURCE`, `SYNAPSE_CATCH2_LOCAL_SOURCE`, `SYNAPSE_SCHEMA_TEST_SUITE_LOCAL_SOURCE`: per-dependency local paths.

Offline inputs are read-only and never mutated; CMake fetches or unpacks them into the build tree (`_deps/`) and enforces the exact same Git commit, clean-tree, and SHA-256 preimage/postimage checks. Missing or tampered offline sources fail closed without falling back to the network.

The mandatory JSON Schema 2020-12 qualification covers 46 files, 384 groups, and 1,302 cases with zero skips. Optional format assertions remain outside the default profile. Remove these corrections only after a pinned upstream replacement passes the same gates; an upstream version bump alone does not establish equivalence.

## Development-only components

| Component | Pin | License / role |
|---|---|---|
| Catch2 | 3.4.0 release archive | BSL-1.0, upstream `LICENSE.txt`; C++ tests. [Test setup](../tests/CMakeLists.txt). |
| JSON Schema Test Suite | `89e83a74014617ffbe79a56d83d14d054cd11417` | MIT, upstream `LICENSE`; test data and offline remote fixtures. [Suite setup](../cmake/SchemaTestSuite.cmake). |
| Node.js | 24.22.1 | Node's release `LICENSE` contains its MIT terms and bundled third-party notices; verifier runtime, outside the C++ target. |
| `@modelcontextprotocol/client` | 2.4.0 | Package metadata says Apache-2.0; its shipped `LICENSE` records the project's Apache-2.0/MIT transition and documentation CC-BY-4.0 terms. Preserve the shipped file. |
| `@modelcontextprotocol/inspector` | 2.12.0 | Package metadata says `SEE LICENSE IN LICENSE`; its shipped file records the same licensing transition. Named-host walkthrough verified; see the [Inspector evidence](verification/m1.md#inspector-web-session). |

The npm [manifest](../tests/interop/package.json) and [lockfile](../tests/interop/package-lock.json) pin the development dependency graph. Use `npm ci --ignore-scripts`. The direct-package rows do not replace the licenses of transitive npm packages; preserve their shipped notices if redistributing those tools. Inspector 2.12.0 bundles client 2.3.1 lineage, while the harness imports client 2.4.0. Neither tool is a runtime dependency of an ordinary C++ consumer.

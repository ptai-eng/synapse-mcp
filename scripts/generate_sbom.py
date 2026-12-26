#!/usr/bin/env python3
"""Deterministic SPDX 2.3 and CycloneDX 1.5 SBOM generator for Synapse MCP.

Uses Python 3 standard library modules only. Extracts every version and commit
pin directly from checked-in repository manifests and fails closed if any
expected pin is missing or inconsistent.
"""

from __future__ import annotations

import argparse
import base64
import datetime
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import uuid
from dataclasses import dataclass
from typing import Any

TOOL_NAME = "synapse-mcp-generate-sbom"
TOOL_VERSION = "1.0.0"
REPO_URL = "https://github.com/ptai-eng/synapse-mcp"
SPDX_LICENSE_LIST_VERSION = "3.23"

HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
HEX128_RE = re.compile(r"^[0-9a-f]{128}$")
HEX40_RE = re.compile(r"^[0-9a-f]{40}$")
ISO8601_UTC_RE = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
SPDX_ID_RE = re.compile(r"^SPDXRef-[A-Za-z0-9.-]+$")
UUID_URN_RE = re.compile(
    r"^urn:uuid:[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$"
)


class SbomError(RuntimeError):
    """Fail-closed error raised on extraction or validation failure."""


@dataclass(frozen=True)
class NpmPackagePin:
    name: str
    version: str
    resolved: str
    sha512: str
    lock_license: str


@dataclass(frozen=True)
class RepoPins:
    project_version: str
    timestamp: str
    nlohmann_version: str
    nlohmann_sha256: str
    jsoncons_version: str
    jsoncons_commit: str
    jsoncons_url: str
    jsoncons_patched_files: tuple[tuple[str, str], ...]
    srell_version: str
    srell_commit: str
    srell_url: str
    srell_qualified_files: tuple[tuple[str, str], ...]
    catch2_version: str
    catch2_url: str
    schema_suite_commit: str
    schema_suite_url: str
    node_version: str
    mcp_client: NpmPackagePin
    mcp_inspector: NpmPackagePin
    npm_lock_package_count: int


def _read_text(path: pathlib.Path) -> str:
    if not path.is_file():
        raise SbomError(f"Required manifest file is missing: {path}")
    return path.read_text(encoding="utf-8")


def _sha256_file(path: pathlib.Path) -> str:
    if not path.is_file():
        raise SbomError(f"Required file for SHA-256 digest is missing: {path}")
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _require_match(pattern: str, text: str, label: str, flags: int = 0) -> re.Match[str]:
    match = re.search(pattern, text, flags)
    if not match:
        raise SbomError(f"Failed to extract required pin: {label}")
    return match


def _resolve_timestamp(source_dir: pathlib.Path) -> str:
    env_epoch = os.environ.get("SOURCE_DATE_EPOCH", "").strip()
    if env_epoch:
        if not re.fullmatch(r"\d+", env_epoch):
            raise SbomError(f"Invalid SOURCE_DATE_EPOCH value: {env_epoch!r}")
        epoch = int(env_epoch)
    else:
        proc = subprocess.run(
            ["git", "-C", str(source_dir), "log", "-1", "--format=%ct"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            check=False,
        )
        raw = proc.stdout.strip()
        if proc.returncode != 0 or not re.fullmatch(r"\d+", raw):
            raise SbomError(
                "Cannot determine deterministic timestamp: set SOURCE_DATE_EPOCH or run against a Git checkout"
            )
        epoch = int(raw)
    dt = datetime.datetime.fromtimestamp(epoch, tz=datetime.timezone.utc)
    return dt.strftime("%Y-%m-%dT%H:%M:%SZ")


def _decode_sri_sha512(integrity: str, label: str) -> str:
    if not integrity.startswith("sha512-"):
        raise SbomError(f"Expected sha512 SRI integrity for {label}, got {integrity!r}")
    try:
        raw = base64.b64decode(integrity[len("sha512-") :], validate=True)
    except Exception as exc:
        raise SbomError(f"Invalid base64 sha512 integrity for {label}") from exc
    hex_digest = raw.hex()
    if not HEX128_RE.fullmatch(hex_digest):
        raise SbomError(f"Decoded sha512 length mismatch for {label}")
    return hex_digest


def _parse_cmake_list(text: str, list_name: str) -> list[str]:
    match = _require_match(
        rf"set\s*\(\s*{re.escape(list_name)}\s+(.*?)\)",
        text,
        f"CMake list {list_name}",
        flags=re.DOTALL,
    )
    items = [tok.strip('"') for tok in match.group(1).split() if tok.strip()]
    if not items:
        raise SbomError(f"Empty CMake list: {list_name}")
    return items


def extract_pins(source_dir: pathlib.Path) -> RepoPins:
    source_dir = source_dir.resolve()

    # 1. Verify root LICENSE and extract project version from CMakeLists.txt
    license_text = _read_text(source_dir / "LICENSE")
    if "MIT License" not in license_text:
        raise SbomError("Root LICENSE file does not declare MIT License")

    cmake_text = _read_text(source_dir / "CMakeLists.txt")
    project_version = _require_match(
        r"project\s*\(\s*synapse_mcp\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)\b",
        cmake_text,
        "CMakeLists.txt synapse_mcp VERSION",
    ).group(1)

    # 2. nlohmann/json vendored header version + SHA-256
    nlohmann_path = source_dir / "include" / "nlohmann" / "json.hpp"
    nlohmann_head = _read_text(nlohmann_path)[:16384]
    nl_major = _require_match(
        r"#define\s+NLOHMANN_JSON_VERSION_MAJOR\s+([0-9]+)",
        nlohmann_head,
        "NLOHMANN_JSON_VERSION_MAJOR",
    ).group(1)
    nl_minor = _require_match(
        r"#define\s+NLOHMANN_JSON_VERSION_MINOR\s+([0-9]+)",
        nlohmann_head,
        "NLOHMANN_JSON_VERSION_MINOR",
    ).group(1)
    nl_patch = _require_match(
        r"#define\s+NLOHMANN_JSON_VERSION_PATCH\s+([0-9]+)",
        nlohmann_head,
        "NLOHMANN_JSON_VERSION_PATCH",
    ).group(1)
    nlohmann_version = f"{nl_major}.{nl_minor}.{nl_patch}"
    nlohmann_sha256 = _sha256_file(nlohmann_path)

    # 3. jsoncons pin & manifest
    jsoncons_patch_text = _read_text(source_dir / "cmake" / "ApplyJsonconsPatch.cmake")
    jsoncons_manifest_text = _read_text(
        source_dir / "cmake" / "patches" / "JsonconsManifest.cmake"
    )
    jsoncons_dep_text = _read_text(source_dir / "cmake" / "JsonconsDependency.cmake")

    jsoncons_commit = _require_match(
        r'set\s*\(\s*(?:commit|_?jsoncons_commit|SYNAPSE_JSONCONS_COMMIT)\s+"([0-9a-f]{40})"\s*\)',
        jsoncons_patch_text,
        "ApplyJsonconsPatch.cmake jsoncons commit",
        flags=re.IGNORECASE,
    ).group(1)
    jsoncons_dep_commit = _require_match(
        r'SYNAPSE_JSONCONS_COMMIT\s+"([0-9a-f]{40})"',
        jsoncons_dep_text,
        "JsonconsDependency.cmake SYNAPSE_JSONCONS_COMMIT",
    ).group(1)
    if jsoncons_commit != jsoncons_dep_commit:
        raise SbomError(
            f"jsoncons commit mismatch between ApplyJsonconsPatch.cmake ({jsoncons_commit}) "
            f"and JsonconsDependency.cmake ({jsoncons_dep_commit})"
        )

    jsoncons_version = _require_match(
        r"jsoncons\s+v([0-9]+\.[0-9]+\.[0-9]+)",
        jsoncons_patch_text,
        "ApplyJsonconsPatch.cmake jsoncons version",
    ).group(1)
    jsoncons_manifest_version = _require_match(
        r"jsoncons\s+v([0-9]+\.[0-9]+\.[0-9]+)",
        jsoncons_manifest_text,
        "JsonconsManifest.cmake jsoncons version",
    ).group(1)
    if jsoncons_version != jsoncons_manifest_version:
        raise SbomError("jsoncons version mismatch between patch driver and manifest")

    jsoncons_url = _require_match(
        r"(https://github\.com/danielaparker/jsoncons\.git)",
        jsoncons_patch_text + "\n" + jsoncons_dep_text,
        "jsoncons upstream repository URL",
    ).group(1)

    jc_files = _parse_cmake_list(jsoncons_manifest_text, "SYNAPSE_JSONCONS_FILES")
    jc_entries: list[tuple[str, str]] = []
    for idx, rel in enumerate(jc_files):
        pre = _require_match(
            rf'set\s*\(\s*SYNAPSE_JSONCONS_PRE_{idx}\s+"([0-9a-f]{{64}})"\s*\)',
            jsoncons_manifest_text,
            f"SYNAPSE_JSONCONS_PRE_{idx}",
        ).group(1)
        post = _require_match(
            rf'set\s*\(\s*SYNAPSE_JSONCONS_POST_{idx}\s+"([0-9a-f]{{64}})"\s*\)',
            jsoncons_manifest_text,
            f"SYNAPSE_JSONCONS_POST_{idx}",
        ).group(1)
        if pre == post:
            raise SbomError(f"jsoncons preimage equals postimage for {rel}")
        jc_entries.append((rel, post))

    # 4. SRELL pin & manifest
    srell_qual_text = _read_text(source_dir / "cmake" / "QualifySrell.cmake")
    srell_manifest_text = _read_text(
        source_dir / "cmake" / "patches" / "SrellManifest.cmake"
    )
    srell_dep_text = _read_text(source_dir / "cmake" / "SrellDependency.cmake")

    srell_commit = _require_match(
        r'set\s*\(\s*(?:commit|_?srell_commit|SYNAPSE_SRELL_COMMIT)\s+"([0-9a-f]{40})"\s*\)',
        srell_qual_text,
        "QualifySrell.cmake SRELL commit",
        flags=re.IGNORECASE,
    ).group(1)
    srell_header_match = _require_match(
        r"#\s*SRELL\s+([0-9]+\.[0-9]+)\s+([0-9a-f]{40})",
        srell_manifest_text,
        "SrellManifest.cmake version and commit",
    )
    srell_version = srell_header_match.group(1)
    if srell_header_match.group(2) != srell_commit:
        raise SbomError("SRELL commit mismatch between QualifySrell.cmake and SrellManifest.cmake")

    srell_url = _require_match(
        r"(https://github\.com/upa-url/srell\.git)",
        srell_qual_text + "\n" + srell_dep_text,
        "SRELL upstream repository URL",
    ).group(1)

    srell_files = _parse_cmake_list(srell_manifest_text, "SYNAPSE_SRELL_FILES")
    srell_entries: list[tuple[str, str]] = []
    for idx, rel in enumerate(srell_files):
        digest = _require_match(
            rf'set\s*\(\s*SYNAPSE_SRELL_SHA_{idx}\s+"([0-9a-f]{{64}})"\s*\)',
            srell_manifest_text,
            f"SYNAPSE_SRELL_SHA_{idx}",
        ).group(1)
        srell_entries.append((rel, digest))

    # 5. Catch2 dev pin
    tests_cmake_text = _read_text(source_dir / "tests" / "CMakeLists.txt")
    catch2_match = _require_match(
        r"(https://github\.com/catchorg/Catch2/archive/refs/tags/v([0-9]+\.[0-9]+\.[0-9]+)\.tar\.gz)",
        tests_cmake_text,
        "tests/CMakeLists.txt Catch2 release URL",
    )
    catch2_url = catch2_match.group(1)
    catch2_version = catch2_match.group(2)

    # 6. JSON Schema Test Suite dev pin
    suite_cmake_text = _read_text(source_dir / "cmake" / "SchemaTestSuite.cmake")
    schema_suite_commit = _require_match(
        r'set\s*\(\s*(?:_suite_pin|_?schema_suite_commit|commit|SYNAPSE_SCHEMA_TEST_SUITE_COMMIT)\s+"([0-9a-f]{40})"\s*\)',
        suite_cmake_text,
        "SchemaTestSuite.cmake commit pin",
        flags=re.IGNORECASE,
    ).group(1)
    schema_suite_url = _require_match(
        r"(https://github\.com/json-schema-org/JSON-Schema-Test-Suite\.git)",
        suite_cmake_text,
        "SchemaTestSuite.cmake repository URL",
    ).group(1)

    # 7. Interop Node.js + npm lockfile pins
    node_version = _read_text(source_dir / "tests" / "interop" / ".node-version").strip()
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", node_version):
        raise SbomError(f"Invalid Node version in tests/interop/.node-version: {node_version!r}")

    pkg_json = json.loads(_read_text(source_dir / "tests" / "interop" / "package.json"))
    lock_json = json.loads(_read_text(source_dir / "tests" / "interop" / "package-lock.json"))
    packages = lock_json.get("packages")
    if not isinstance(packages, dict) or "" not in packages:
        raise SbomError("tests/interop/package-lock.json is missing packages table")

    pkg_dev = pkg_json.get("devDependencies", {})
    lock_dev = packages[""].get("devDependencies", {})
    if pkg_dev != lock_dev:
        raise SbomError("devDependencies mismatch between package.json and package-lock.json")

    def extract_npm(pkg_name: str) -> NpmPackagePin:
        declared = pkg_dev.get(pkg_name)
        entry = packages.get(f"node_modules/{pkg_name}")
        if not declared or not isinstance(entry, dict):
            raise SbomError(f"Missing locked npm package entry: {pkg_name}")
        version = entry.get("version", "")
        if version != declared:
            raise SbomError(
                f"npm version mismatch for {pkg_name}: declared {declared} vs locked {version}"
            )
        resolved = entry.get("resolved", "")
        if not resolved.startswith("https://"):
            raise SbomError(f"Missing resolved HTTPS tarball URL for {pkg_name}")
        sha512 = _decode_sri_sha512(entry.get("integrity", ""), pkg_name)
        lock_license = entry.get("license", "")
        if not lock_license:
            raise SbomError(f"Missing license metadata for {pkg_name}")
        return NpmPackagePin(
            name=pkg_name,
            version=version,
            resolved=resolved,
            sha512=sha512,
            lock_license=lock_license,
        )

    mcp_client = extract_npm("@modelcontextprotocol/client")
    mcp_inspector = extract_npm("@modelcontextprotocol/inspector")
    npm_lock_package_count = sum(1 for key in packages if key.startswith("node_modules/"))
    if npm_lock_package_count < 2:
        raise SbomError("Unexpectedly small npm package-lock.json graph")

    timestamp = _resolve_timestamp(source_dir)

    return RepoPins(
        project_version=project_version,
        timestamp=timestamp,
        nlohmann_version=nlohmann_version,
        nlohmann_sha256=nlohmann_sha256,
        jsoncons_version=jsoncons_version,
        jsoncons_commit=jsoncons_commit,
        jsoncons_url=jsoncons_url,
        jsoncons_patched_files=tuple(jc_entries),
        srell_version=srell_version,
        srell_commit=srell_commit,
        srell_url=srell_url,
        srell_qualified_files=tuple(srell_entries),
        catch2_version=catch2_version,
        catch2_url=catch2_url,
        schema_suite_commit=schema_suite_commit,
        schema_suite_url=schema_suite_url,
        node_version=node_version,
        mcp_client=mcp_client,
        mcp_inspector=mcp_inspector,
        npm_lock_package_count=npm_lock_package_count,
    )


def _deterministic_uuid(pins: RepoPins) -> str:
    seed_payload = json.dumps(
        {
            "project_version": pins.project_version,
            "timestamp": pins.timestamp,
            "nlohmann": [pins.nlohmann_version, pins.nlohmann_sha256],
            "jsoncons": [pins.jsoncons_version, pins.jsoncons_commit, list(pins.jsoncons_patched_files)],
            "srell": [pins.srell_version, pins.srell_commit, list(pins.srell_qualified_files)],
            "catch2": pins.catch2_version,
            "schema_suite": pins.schema_suite_commit,
            "node": pins.node_version,
            "mcp_client": [pins.mcp_client.version, pins.mcp_client.sha512],
            "mcp_inspector": [pins.mcp_inspector.version, pins.mcp_inspector.sha512],
        },
        sort_keys=True,
        separators=(",", ":"),
    )
    fingerprint = hashlib.sha256(seed_payload.encode("utf-8")).hexdigest()
    return str(
        uuid.uuid5(
            uuid.NAMESPACE_URL,
            f"{REPO_URL}/sbom/{pins.project_version}/{fingerprint}",
        )
    )


def build_spdx_2_3(pins: RepoPins) -> dict[str, Any]:
    doc_uuid = _deterministic_uuid(pins)
    jc_summary = ", ".join(f"{name}={digest[:12]}" for name, digest in pins.jsoncons_patched_files)
    srell_summary = ", ".join(f"{name}={digest[:12]}" for name, digest in pins.srell_qualified_files)

    packages: list[dict[str, Any]] = [
        {
            "SPDXID": "SPDXRef-Package-synapse-mcp",
            "name": "synapse-mcp",
            "versionInfo": pins.project_version,
            "downloadLocation": f"{REPO_URL}/releases/tag/v{pins.project_version}",
            "filesAnalyzed": False,
            "supplier": "Organization: Synapse MCP Contributors",
            "homepage": REPO_URL,
            "licenseConcluded": "MIT",
            "licenseDeclared": "MIT",
            "copyrightText": "Copyright (c) 2026 Synapse MCP Contributors",
            "primaryPackagePurpose": "LIBRARY",
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": f"pkg:github/ptai-eng/synapse-mcp@v{pins.project_version}",
                }
            ],
            "comment": "Header-only C++23 MCP server SDK (synapse::mcp).",
        },
        {
            "SPDXID": "SPDXRef-Package-nlohmann-json",
            "name": "nlohmann/json",
            "versionInfo": pins.nlohmann_version,
            "downloadLocation": f"https://github.com/nlohmann/json/releases/tag/v{pins.nlohmann_version}",
            "filesAnalyzed": False,
            "supplier": "Person: Niels Lohmann",
            "homepage": "https://json.nlohmann.me",
            "licenseConcluded": "MIT",
            "licenseDeclared": "MIT",
            "copyrightText": "Copyright (c) 2013-2023 Niels Lohmann",
            "primaryPackagePurpose": "LIBRARY",
            "checksums": [
                {"algorithm": "SHA256", "checksumValue": pins.nlohmann_sha256}
            ],
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": f"pkg:github/nlohmann/json@v{pins.nlohmann_version}",
                }
            ],
            "comment": "Core runtime header dependency vendored at include/nlohmann/json.hpp.",
        },
        {
            "SPDXID": "SPDXRef-Package-jsoncons",
            "name": "jsoncons",
            "versionInfo": f"{pins.jsoncons_version}+{pins.jsoncons_commit[:12]}",
            "downloadLocation": f"git+{pins.jsoncons_url}@{pins.jsoncons_commit}",
            "filesAnalyzed": False,
            "supplier": "Person: Daniel Parker",
            "homepage": "https://github.com/danielaparker/jsoncons",
            "licenseConcluded": "BSL-1.0",
            "licenseDeclared": "BSL-1.0",
            "copyrightText": "Copyright (c) Daniel Parker (see upstream LICENSE)",
            "primaryPackagePurpose": "LIBRARY",
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": f"pkg:github/danielaparker/jsoncons@{pins.jsoncons_commit}",
                }
            ],
            "comment": (
                f"Core runtime header dependency pinned at commit {pins.jsoncons_commit} "
                f"(v{pins.jsoncons_version}) with ADR-003/ADR-004 build-tree correction "
                f"across {len(pins.jsoncons_patched_files)} headers ({jc_summary})."
            ),
        },
        {
            "SPDXID": "SPDXRef-Package-srell",
            "name": "srell",
            "versionInfo": f"{pins.srell_version}+{pins.srell_commit[:12]}",
            "downloadLocation": f"git+{pins.srell_url}@{pins.srell_commit}",
            "filesAnalyzed": False,
            "supplier": "Person: Nozomu Katoo (mirrored at upa-url/srell)",
            "homepage": "https://www.akenotsuki.com/misc/srell/en/",
            "licenseConcluded": "BSD-2-Clause",
            "licenseDeclared": "BSD-2-Clause",
            "copyrightText": (
                "Copyright (c) 2012-2026, Nozomu Katoo (SRELL BSD-2-Clause, srell-src/license.txt) "
                "and Unicode, Inc. generated Unicode data notices in srell_ucfdata2.h and srell_updata3.h"
            ),
            "primaryPackagePurpose": "LIBRARY",
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": f"pkg:github/upa-url/srell@{pins.srell_commit}",
                }
            ],
            "comment": (
                f"Core transitive UTF-8 Unicode regex header dependency pinned at commit "
                f"{pins.srell_commit} ({pins.srell_version}); qualified files: {srell_summary}."
            ),
        },
        {
            "SPDXID": "SPDXRef-Package-catch2",
            "name": "Catch2",
            "versionInfo": pins.catch2_version,
            "downloadLocation": pins.catch2_url,
            "filesAnalyzed": False,
            "supplier": "Organization: Catch2 Authors",
            "homepage": "https://github.com/catchorg/Catch2",
            "licenseConcluded": "BSL-1.0",
            "licenseDeclared": "BSL-1.0",
            "copyrightText": "Copyright (c) Two Blue Cubes Ltd. / Catch2 Authors",
            "primaryPackagePurpose": "LIBRARY",
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": f"pkg:github/catchorg/Catch2@v{pins.catch2_version}",
                }
            ],
            "comment": "Development-only C++ unit test framework (excluded from synapse::mcp runtime target).",
        },
        {
            "SPDXID": "SPDXRef-Package-json-schema-test-suite",
            "name": "JSON-Schema-Test-Suite",
            "versionInfo": pins.schema_suite_commit,
            "downloadLocation": f"git+{pins.schema_suite_url}@{pins.schema_suite_commit}",
            "filesAnalyzed": False,
            "supplier": "Organization: JSON Schema Organization",
            "homepage": "https://github.com/json-schema-org/JSON-Schema-Test-Suite",
            "licenseConcluded": "MIT",
            "licenseDeclared": "MIT",
            "copyrightText": "Copyright (c) JSON Schema Test Suite Contributors",
            "primaryPackagePurpose": "DATA",
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": (
                        f"pkg:github/json-schema-org/JSON-Schema-Test-Suite@{pins.schema_suite_commit}"
                    ),
                }
            ],
            "comment": "Development-only official Draft 2020-12 qualification fixtures.",
        },
        {
            "SPDXID": "SPDXRef-Package-nodejs",
            "name": "Node.js",
            "versionInfo": pins.node_version,
            "downloadLocation": f"https://nodejs.org/dist/v{pins.node_version}/",
            "filesAnalyzed": False,
            "supplier": "Organization: OpenJS Foundation",
            "homepage": "https://nodejs.org/",
            "licenseConcluded": "MIT",
            "licenseDeclared": "MIT",
            "copyrightText": "Copyright Node.js contributors (MIT and bundled third-party notices)",
            "primaryPackagePurpose": "APPLICATION",
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": f"pkg:generic/nodejs@{pins.node_version}",
                }
            ],
            "comment": "Development-only interop verifier runtime pinned in tests/interop/.node-version.",
        },
        {
            "SPDXID": "SPDXRef-Package-mcp-client",
            "name": pins.mcp_client.name,
            "versionInfo": pins.mcp_client.version,
            "downloadLocation": pins.mcp_client.resolved,
            "filesAnalyzed": False,
            "supplier": "Organization: Model Context Protocol",
            "homepage": "https://github.com/modelcontextprotocol/typescript-sdk",
            "licenseConcluded": "Apache-2.0",
            "licenseDeclared": "Apache-2.0",
            "copyrightText": "Model Context Protocol contributors (see shipped LICENSE; Apache-2.0/MIT transition and CC-BY-4.0 docs)",
            "primaryPackagePurpose": "LIBRARY",
            "checksums": [
                {"algorithm": "SHA512", "checksumValue": pins.mcp_client.sha512}
            ],
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": (
                        f"pkg:npm/%40modelcontextprotocol/client@{pins.mcp_client.version}"
                    ),
                }
            ],
            "comment": (
                f"Development-only official TypeScript client verifier pinned in "
                f"tests/interop/package-lock.json ({pins.npm_lock_package_count} locked npm entries total)."
            ),
        },
        {
            "SPDXID": "SPDXRef-Package-mcp-inspector",
            "name": pins.mcp_inspector.name,
            "versionInfo": pins.mcp_inspector.version,
            "downloadLocation": pins.mcp_inspector.resolved,
            "filesAnalyzed": False,
            "supplier": "Organization: Model Context Protocol",
            "homepage": "https://github.com/modelcontextprotocol/inspector",
            "licenseConcluded": "NOASSERTION",
            "licenseDeclared": "NOASSERTION",
            "copyrightText": (
                "Model Context Protocol contributors (package metadata: "
                f"{pins.mcp_inspector.lock_license}; shipped LICENSE records Apache-2.0/MIT transition and CC-BY-4.0 docs)"
            ),
            "primaryPackagePurpose": "APPLICATION",
            "checksums": [
                {"algorithm": "SHA512", "checksumValue": pins.mcp_inspector.sha512}
            ],
            "externalRefs": [
                {
                    "referenceCategory": "PACKAGE-MANAGER",
                    "referenceType": "purl",
                    "referenceLocator": (
                        f"pkg:npm/%40modelcontextprotocol/inspector@{pins.mcp_inspector.version}"
                    ),
                }
            ],
            "comment": (
                f"Development-only MCP Inspector verifier pinned in tests/interop/package-lock.json "
                f"(lockfile license field: {pins.mcp_inspector.lock_license})."
            ),
        },
    ]

    relationships = [
        {
            "spdxElementId": "SPDXRef-DOCUMENT",
            "relationshipType": "DESCRIBES",
            "relatedSpdxElement": "SPDXRef-Package-synapse-mcp",
        },
        {
            "spdxElementId": "SPDXRef-Package-synapse-mcp",
            "relationshipType": "DEPENDS_ON",
            "relatedSpdxElement": "SPDXRef-Package-nlohmann-json",
        },
        {
            "spdxElementId": "SPDXRef-Package-synapse-mcp",
            "relationshipType": "DEPENDS_ON",
            "relatedSpdxElement": "SPDXRef-Package-jsoncons",
        },
        {
            "spdxElementId": "SPDXRef-Package-jsoncons",
            "relationshipType": "DEPENDS_ON",
            "relatedSpdxElement": "SPDXRef-Package-srell",
        },
        {
            "spdxElementId": "SPDXRef-Package-catch2",
            "relationshipType": "DEV_DEPENDENCY_OF",
            "relatedSpdxElement": "SPDXRef-Package-synapse-mcp",
        },
        {
            "spdxElementId": "SPDXRef-Package-json-schema-test-suite",
            "relationshipType": "DEV_DEPENDENCY_OF",
            "relatedSpdxElement": "SPDXRef-Package-synapse-mcp",
        },
        {
            "spdxElementId": "SPDXRef-Package-nodejs",
            "relationshipType": "DEV_DEPENDENCY_OF",
            "relatedSpdxElement": "SPDXRef-Package-synapse-mcp",
        },
        {
            "spdxElementId": "SPDXRef-Package-mcp-client",
            "relationshipType": "DEV_DEPENDENCY_OF",
            "relatedSpdxElement": "SPDXRef-Package-synapse-mcp",
        },
        {
            "spdxElementId": "SPDXRef-Package-mcp-inspector",
            "relationshipType": "DEV_DEPENDENCY_OF",
            "relatedSpdxElement": "SPDXRef-Package-synapse-mcp",
        },
    ]

    return {
        "spdxVersion": "SPDX-2.3",
        "dataLicense": "CC0-1.0",
        "SPDXID": "SPDXRef-DOCUMENT",
        "name": f"synapse-mcp-{pins.project_version}",
        "documentNamespace": f"{REPO_URL}/spdx/synapse-mcp-{pins.project_version}-{doc_uuid}",
        "creationInfo": {
            "created": pins.timestamp,
            "creators": [
                f"Tool: {TOOL_NAME}-{TOOL_VERSION}",
                "Organization: Synapse MCP Contributors",
            ],
            "licenseListVersion": SPDX_LICENSE_LIST_VERSION,
        },
        "documentDescribes": ["SPDXRef-Package-synapse-mcp"],
        "packages": packages,
        "relationships": relationships,
    }


def build_cyclonedx_1_5(pins: RepoPins) -> dict[str, Any]:
    doc_uuid = _deterministic_uuid(pins)

    components: list[dict[str, Any]] = [
        {
            "type": "library",
            "bom-ref": "nlohmann-json",
            "name": "nlohmann/json",
            "version": pins.nlohmann_version,
            "scope": "required",
            "purl": f"pkg:github/nlohmann/json@v{pins.nlohmann_version}",
            "licenses": [{"license": {"id": "MIT"}}],
            "hashes": [{"alg": "SHA-256", "content": pins.nlohmann_sha256}],
            "externalReferences": [
                {
                    "type": "vcs",
                    "url": "https://github.com/nlohmann/json",
                },
                {
                    "type": "license",
                    "url": f"https://github.com/nlohmann/json/blob/v{pins.nlohmann_version}/LICENSE.MIT",
                },
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "runtime-header"},
                {"name": "synapse:source-path", "value": "include/nlohmann/json.hpp"},
            ],
        },
        {
            "type": "library",
            "bom-ref": "jsoncons",
            "name": "jsoncons",
            "version": f"{pins.jsoncons_version}+{pins.jsoncons_commit[:12]}",
            "scope": "required",
            "purl": f"pkg:github/danielaparker/jsoncons@{pins.jsoncons_commit}",
            "licenses": [{"license": {"id": "BSL-1.0"}}],
            "externalReferences": [
                {"type": "vcs", "url": pins.jsoncons_url},
                {
                    "type": "license",
                    "url": f"https://github.com/danielaparker/jsoncons/blob/{pins.jsoncons_commit}/LICENSE",
                },
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "runtime-header"},
                {"name": "synapse:git-commit", "value": pins.jsoncons_commit},
                {"name": "synapse:upstream-version", "value": pins.jsoncons_version},
                {
                    "name": "synapse:qualified-patch-count",
                    "value": str(len(pins.jsoncons_patched_files)),
                },
            ],
        },
        {
            "type": "library",
            "bom-ref": "srell",
            "name": "srell",
            "version": f"{pins.srell_version}+{pins.srell_commit[:12]}",
            "scope": "required",
            "author": "Nozomu Katoo",
            "supplier": {"name": "Nozomu Katoo (mirrored at upa-url/srell)"},
            "copyright": (
                "Copyright (c) 2012-2026, Nozomu Katoo (SRELL BSD-2-Clause, srell-src/license.txt) "
                "and Unicode, Inc. generated Unicode data notices in srell_ucfdata2.h and srell_updata3.h"
            ),
            "purl": f"pkg:github/upa-url/srell@{pins.srell_commit}",
            "licenses": [
                {"license": {"id": "BSD-2-Clause"}},
                {"license": {"name": "Unicode-Data-Notice (see srell_ucfdata2.h and srell_updata3.h)"}},
            ],
            "externalReferences": [
                {"type": "vcs", "url": pins.srell_url},
                {
                    "type": "license",
                    "url": f"https://github.com/upa-url/srell/blob/{pins.srell_commit}/srell-src/license.txt",
                },
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "runtime-header"},
                {"name": "synapse:git-commit", "value": pins.srell_commit},
                {"name": "synapse:upstream-version", "value": pins.srell_version},
                {
                    "name": "synapse:qualified-file-count",
                    "value": str(len(pins.srell_qualified_files)),
                },
            ],
        },
        {
            "type": "application",
            "bom-ref": "synapse-mcp-dev-tools",
            "name": "synapse-mcp-dev-tools",
            "version": pins.project_version,
            "scope": "optional",
            "purl": f"pkg:github/ptai-eng/synapse-mcp@v{pins.project_version}#tests",
            "licenses": [{"license": {"id": "MIT"}}],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "dev-only"},
                {
                    "name": "synapse:npm-lockfile-entries",
                    "value": str(pins.npm_lock_package_count),
                },
            ],
        },
        {
            "type": "library",
            "bom-ref": "catch2",
            "name": "Catch2",
            "version": pins.catch2_version,
            "scope": "optional",
            "purl": f"pkg:github/catchorg/Catch2@v{pins.catch2_version}",
            "licenses": [{"license": {"id": "BSL-1.0"}}],
            "externalReferences": [
                {"type": "distribution", "url": pins.catch2_url},
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "dev-only"},
                {"name": "synapse:role", "value": "cpp-test-framework"},
            ],
        },
        {
            "type": "data",
            "bom-ref": "json-schema-test-suite",
            "name": "JSON-Schema-Test-Suite",
            "version": pins.schema_suite_commit,
            "scope": "optional",
            "purl": f"pkg:github/json-schema-org/JSON-Schema-Test-Suite@{pins.schema_suite_commit}",
            "licenses": [{"license": {"id": "MIT"}}],
            "externalReferences": [
                {"type": "vcs", "url": pins.schema_suite_url},
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "dev-only"},
                {"name": "synapse:git-commit", "value": pins.schema_suite_commit},
            ],
        },
        {
            "type": "application",
            "bom-ref": "nodejs",
            "name": "Node.js",
            "version": pins.node_version,
            "scope": "optional",
            "purl": f"pkg:generic/nodejs@{pins.node_version}",
            "licenses": [{"license": {"id": "MIT"}}],
            "externalReferences": [
                {"type": "distribution", "url": f"https://nodejs.org/dist/v{pins.node_version}/"},
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "dev-only"},
                {"name": "synapse:role", "value": "interop-verifier-runtime"},
            ],
        },
        {
            "type": "library",
            "bom-ref": "mcp-client",
            "name": pins.mcp_client.name,
            "version": pins.mcp_client.version,
            "scope": "optional",
            "purl": f"pkg:npm/%40modelcontextprotocol/client@{pins.mcp_client.version}",
            "licenses": [{"license": {"id": "Apache-2.0"}}],
            "hashes": [{"alg": "SHA-512", "content": pins.mcp_client.sha512}],
            "externalReferences": [
                {"type": "distribution", "url": pins.mcp_client.resolved},
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "dev-only"},
                {"name": "synapse:role", "value": "official-interop-client"},
            ],
        },
        {
            "type": "application",
            "bom-ref": "mcp-inspector",
            "name": pins.mcp_inspector.name,
            "version": pins.mcp_inspector.version,
            "scope": "optional",
            "purl": f"pkg:npm/%40modelcontextprotocol/inspector@{pins.mcp_inspector.version}",
            "licenses": [{"license": {"name": pins.mcp_inspector.lock_license}}],
            "hashes": [{"alg": "SHA-512", "content": pins.mcp_inspector.sha512}],
            "externalReferences": [
                {"type": "distribution", "url": pins.mcp_inspector.resolved},
            ],
            "properties": [
                {"name": "synapse:dependency-scope", "value": "dev-only"},
                {"name": "synapse:role", "value": "official-inspector-verifier"},
            ],
        },
    ]

    dependencies = [
        {"ref": "synapse-mcp", "dependsOn": ["nlohmann-json", "jsoncons"]},
        {"ref": "nlohmann-json", "dependsOn": []},
        {"ref": "jsoncons", "dependsOn": ["srell"]},
        {"ref": "srell", "dependsOn": []},
        {
            "ref": "synapse-mcp-dev-tools",
            "dependsOn": [
                "catch2",
                "json-schema-test-suite",
                "nodejs",
                "mcp-client",
                "mcp-inspector",
            ],
        },
        {"ref": "catch2", "dependsOn": []},
        {"ref": "json-schema-test-suite", "dependsOn": []},
        {"ref": "nodejs", "dependsOn": []},
        {"ref": "mcp-client", "dependsOn": []},
        {"ref": "mcp-inspector", "dependsOn": []},
    ]

    return {
        "$schema": "http://cyclonedx.org/schema/bom-1.5.schema.json",
        "bomFormat": "CycloneDX",
        "specVersion": "1.5",
        "serialNumber": f"urn:uuid:{doc_uuid}",
        "version": 1,
        "metadata": {
            "timestamp": pins.timestamp,
            "tools": {
                "components": [
                    {
                        "type": "application",
                        "name": TOOL_NAME,
                        "version": TOOL_VERSION,
                    }
                ]
            },
            "component": {
                "type": "library",
                "bom-ref": "synapse-mcp",
                "name": "synapse-mcp",
                "version": pins.project_version,
                "purl": f"pkg:github/ptai-eng/synapse-mcp@v{pins.project_version}",
                "licenses": [{"license": {"id": "MIT"}}],
                "externalReferences": [
                    {"type": "vcs", "url": REPO_URL},
                ],
                "properties": [
                    {"name": "synapse:target", "value": "synapse::mcp"},
                    {"name": "synapse:packaging", "value": "header-only-cpp23"},
                ],
            },
        },
        "components": components,
        "dependencies": dependencies,
    }


def validate_spdx_document(doc: dict[str, Any], pins: RepoPins) -> None:
    if doc.get("spdxVersion") != "SPDX-2.3":
        raise SbomError("SPDX validation failed: spdxVersion must be SPDX-2.3")
    if doc.get("dataLicense") != "CC0-1.0":
        raise SbomError("SPDX validation failed: dataLicense must be CC0-1.0")
    if doc.get("SPDXID") != "SPDXRef-DOCUMENT":
        raise SbomError("SPDX validation failed: root SPDXID must be SPDXRef-DOCUMENT")
    ns = doc.get("documentNamespace", "")
    if not isinstance(ns, str) or not ns.startswith("https://"):
        raise SbomError("SPDX validation failed: invalid documentNamespace")

    creation = doc.get("creationInfo", {})
    if not ISO8601_UTC_RE.fullmatch(creation.get("created", "")):
        raise SbomError("SPDX validation failed: invalid creationInfo.created timestamp")
    if not creation.get("creators"):
        raise SbomError("SPDX validation failed: empty creationInfo.creators")

    packages = doc.get("packages")
    if not isinstance(packages, list) or not packages:
        raise SbomError("SPDX validation failed: packages list is empty")

    pkg_by_id: dict[str, dict[str, Any]] = {}
    required_pkg_fields = (
        "SPDXID",
        "name",
        "versionInfo",
        "downloadLocation",
        "licenseConcluded",
        "licenseDeclared",
        "copyrightText",
    )
    for pkg in packages:
        for field in required_pkg_fields:
            if not pkg.get(field):
                raise SbomError(f"SPDX validation failed: package missing {field}: {pkg}")
        spdx_id = pkg["SPDXID"]
        if not SPDX_ID_RE.fullmatch(spdx_id):
            raise SbomError(f"SPDX validation failed: malformed SPDXID {spdx_id}")
        if spdx_id in pkg_by_id:
            raise SbomError(f"SPDX validation failed: duplicate SPDXID {spdx_id}")
        if pkg.get("filesAnalyzed") is not False:
            raise SbomError(f"SPDX validation failed: filesAnalyzed must be false on {spdx_id}")
        ext_refs = pkg.get("externalRefs") or []
        if not any(ref.get("referenceType") == "purl" and str(ref.get("referenceLocator", "")).startswith("pkg:") for ref in ext_refs):
            raise SbomError(f"SPDX validation failed: missing purl externalRef on {spdx_id}")
        for checksum in pkg.get("checksums") or []:
            alg = checksum.get("algorithm")
            val = checksum.get("checksumValue", "")
            if alg == "SHA256" and not HEX64_RE.fullmatch(val):
                raise SbomError(f"SPDX validation failed: invalid SHA256 on {spdx_id}")
            if alg == "SHA512" and not HEX128_RE.fullmatch(val):
                raise SbomError(f"SPDX validation failed: invalid SHA512 on {spdx_id}")
        pkg_by_id[spdx_id] = pkg

    valid_ids = set(pkg_by_id) | {"SPDXRef-DOCUMENT"}
    relationships = doc.get("relationships")
    if not isinstance(relationships, list) or not relationships:
        raise SbomError("SPDX validation failed: missing relationships")

    referenced_pkg_ids: set[str] = set()
    has_describes = False
    runtime_edges: set[tuple[str, str]] = set()
    dev_ids: set[str] = set()
    for rel in relationships:
        src = rel.get("spdxElementId")
        rtype = rel.get("relationshipType")
        dst = rel.get("relatedSpdxElement")
        if src not in valid_ids or dst not in valid_ids:
            raise SbomError(f"SPDX validation failed: dangling relationship {rel}")
        if src != "SPDXRef-DOCUMENT":
            referenced_pkg_ids.add(src)
        if dst != "SPDXRef-DOCUMENT":
            referenced_pkg_ids.add(dst)
        if src == "SPDXRef-DOCUMENT" and rtype == "DESCRIBES" and dst == "SPDXRef-Package-synapse-mcp":
            has_describes = True
        if rtype == "DEPENDS_ON":
            runtime_edges.add((src, dst))
        if rtype == "DEV_DEPENDENCY_OF" and dst == "SPDXRef-Package-synapse-mcp":
            dev_ids.add(src)

    if not has_describes:
        raise SbomError("SPDX validation failed: missing DOCUMENT DESCRIBES root package")
    if referenced_pkg_ids != set(pkg_by_id):
        orphans = sorted(set(pkg_by_id) - referenced_pkg_ids)
        raise SbomError(f"SPDX validation failed: orphan packages {orphans}")

    expected_runtime = {
        ("SPDXRef-Package-synapse-mcp", "SPDXRef-Package-nlohmann-json"),
        ("SPDXRef-Package-synapse-mcp", "SPDXRef-Package-jsoncons"),
        ("SPDXRef-Package-jsoncons", "SPDXRef-Package-srell"),
    }
    if runtime_edges != expected_runtime:
        raise SbomError(
            f"SPDX validation failed: unexpected runtime DEPENDS_ON graph {runtime_edges}"
        )
    expected_dev = {
        "SPDXRef-Package-catch2",
        "SPDXRef-Package-json-schema-test-suite",
        "SPDXRef-Package-nodejs",
        "SPDXRef-Package-mcp-client",
        "SPDXRef-Package-mcp-inspector",
    }
    if dev_ids != expected_dev:
        raise SbomError(f"SPDX validation failed: unexpected DEV_DEPENDENCY_OF set {dev_ids}")

    # Pin consistency checks
    assert_checks = [
        (pkg_by_id["SPDXRef-Package-synapse-mcp"]["versionInfo"] == pins.project_version, "synapse-mcp version"),
        (pkg_by_id["SPDXRef-Package-nlohmann-json"]["versionInfo"] == pins.nlohmann_version, "nlohmann/json version"),
        (pkg_by_id["SPDXRef-Package-nlohmann-json"]["checksums"][0]["checksumValue"] == pins.nlohmann_sha256, "nlohmann/json sha256"),
        (pins.jsoncons_commit in pkg_by_id["SPDXRef-Package-jsoncons"]["downloadLocation"], "jsoncons commit"),
        (pins.jsoncons_version in pkg_by_id["SPDXRef-Package-jsoncons"]["versionInfo"], "jsoncons version"),
        (pins.srell_commit in pkg_by_id["SPDXRef-Package-srell"]["downloadLocation"], "srell commit"),
        (pins.srell_version in pkg_by_id["SPDXRef-Package-srell"]["versionInfo"], "srell version"),
        ("Nozomu Katoo" in pkg_by_id["SPDXRef-Package-srell"].get("supplier", ""), "srell supplier"),
        ("Nozomu Katoo" in pkg_by_id["SPDXRef-Package-srell"]["copyrightText"], "srell copyright author"),
        ("Unicode" in pkg_by_id["SPDXRef-Package-srell"]["copyrightText"], "srell Unicode notice"),
        (pkg_by_id["SPDXRef-Package-catch2"]["versionInfo"] == pins.catch2_version, "Catch2 version"),
        (pkg_by_id["SPDXRef-Package-json-schema-test-suite"]["versionInfo"] == pins.schema_suite_commit, "JSON Schema Test Suite commit"),
        (pkg_by_id["SPDXRef-Package-nodejs"]["versionInfo"] == pins.node_version, "Node.js version"),
        (pkg_by_id["SPDXRef-Package-mcp-client"]["versionInfo"] == pins.mcp_client.version, "MCP client version"),
        (pkg_by_id["SPDXRef-Package-mcp-client"]["checksums"][0]["checksumValue"] == pins.mcp_client.sha512, "MCP client sha512"),
        (pkg_by_id["SPDXRef-Package-mcp-inspector"]["versionInfo"] == pins.mcp_inspector.version, "MCP inspector version"),
        (pkg_by_id["SPDXRef-Package-mcp-inspector"]["checksums"][0]["checksumValue"] == pins.mcp_inspector.sha512, "MCP inspector sha512"),
    ]
    for ok, label in assert_checks:
        if not ok:
            raise SbomError(f"SPDX pin consistency check failed: {label}")


def validate_cyclonedx_document(doc: dict[str, Any], pins: RepoPins) -> None:
    if doc.get("bomFormat") != "CycloneDX":
        raise SbomError("CycloneDX validation failed: bomFormat must be CycloneDX")
    if doc.get("specVersion") != "1.5":
        raise SbomError("CycloneDX validation failed: specVersion must be 1.5")
    if doc.get("version") != 1:
        raise SbomError("CycloneDX validation failed: version must be 1")
    if not UUID_URN_RE.fullmatch(doc.get("serialNumber", "")):
        raise SbomError("CycloneDX validation failed: invalid serialNumber URN")

    meta = doc.get("metadata", {})
    if not ISO8601_UTC_RE.fullmatch(meta.get("timestamp", "")):
        raise SbomError("CycloneDX validation failed: invalid metadata.timestamp")
    root = meta.get("component")
    if not isinstance(root, dict) or root.get("bom-ref") != "synapse-mcp":
        raise SbomError("CycloneDX validation failed: missing metadata.component synapse-mcp")
    if root.get("version") != pins.project_version:
        raise SbomError("CycloneDX validation failed: root version mismatch")

    components = doc.get("components")
    if not isinstance(components, list) or not components:
        raise SbomError("CycloneDX validation failed: empty components list")

    by_ref: dict[str, dict[str, Any]] = {root["bom-ref"]: root}
    valid_types = {"application", "framework", "library", "container", "platform", "operating-system", "device", "device-driver", "firmware", "file", "machine-learning-model", "data"}
    for comp in components:
        ref = comp.get("bom-ref")
        if not ref or ref in by_ref:
            raise SbomError(f"CycloneDX validation failed: missing or duplicate bom-ref {ref!r}")
        if comp.get("type") not in valid_types:
            raise SbomError(f"CycloneDX validation failed: invalid component type on {ref}")
        for field in ("name", "version", "purl", "scope"):
            if not comp.get(field):
                raise SbomError(f"CycloneDX validation failed: component {ref} missing {field}")
        if comp["scope"] not in ("required", "optional", "excluded"):
            raise SbomError(f"CycloneDX validation failed: invalid scope on {ref}")
        if not comp.get("purl", "").startswith("pkg:"):
            raise SbomError(f"CycloneDX validation failed: invalid purl on {ref}")
        licenses = comp.get("licenses")
        if not isinstance(licenses, list) or not licenses:
            raise SbomError(f"CycloneDX validation failed: missing licenses on {ref}")
        for h in comp.get("hashes") or []:
            alg = h.get("alg")
            val = h.get("content", "")
            if alg == "SHA-256" and not HEX64_RE.fullmatch(val):
                raise SbomError(f"CycloneDX validation failed: invalid SHA-256 on {ref}")
            if alg == "SHA-512" and not HEX128_RE.fullmatch(val):
                raise SbomError(f"CycloneDX validation failed: invalid SHA-512 on {ref}")
        by_ref[ref] = comp

    dependencies = doc.get("dependencies")
    if not isinstance(dependencies, list) or not dependencies:
        raise SbomError("CycloneDX validation failed: empty dependencies list")

    dep_map: dict[str, list[str]] = {}
    for entry in dependencies:
        ref = entry.get("ref")
        deps = entry.get("dependsOn")
        if ref not in by_ref or not isinstance(deps, list):
            raise SbomError(f"CycloneDX validation failed: invalid dependency entry {entry}")
        if ref in dep_map:
            raise SbomError(f"CycloneDX validation failed: duplicate dependency ref {ref}")
        for target in deps:
            if target not in by_ref:
                raise SbomError(f"CycloneDX validation failed: dangling dependsOn target {target}")
        dep_map[ref] = deps

    if set(dep_map) != set(by_ref):
        missing = sorted(set(by_ref) - set(dep_map))
        raise SbomError(f"CycloneDX validation failed: components missing from dependencies graph: {missing}")

    if set(dep_map["synapse-mcp"]) != {"nlohmann-json", "jsoncons"}:
        raise SbomError(
            f"CycloneDX validation failed: root runtime dependsOn contaminated: {dep_map['synapse-mcp']}"
        )
    if set(dep_map["jsoncons"]) != {"srell"}:
        raise SbomError(f"CycloneDX validation failed: jsoncons dependsOn mismatch: {dep_map['jsoncons']}")
    expected_dev_refs = {"catch2", "json-schema-test-suite", "nodejs", "mcp-client", "mcp-inspector"}
    if set(dep_map["synapse-mcp-dev-tools"]) != expected_dev_refs:
        raise SbomError("CycloneDX validation failed: dev dependency graph mismatch")

    for core_ref in ("nlohmann-json", "jsoncons", "srell"):
        if by_ref[core_ref]["scope"] != "required":
            raise SbomError(f"CycloneDX validation failed: core component {core_ref} must have scope=required")
    for dev_ref in expected_dev_refs | {"synapse-mcp-dev-tools"}:
        if by_ref[dev_ref]["scope"] != "optional":
            raise SbomError(f"CycloneDX validation failed: dev component {dev_ref} must have scope=optional")

    # Pin consistency checks
    assert_checks = [
        (by_ref["nlohmann-json"]["version"] == pins.nlohmann_version, "nlohmann/json version"),
        (by_ref["nlohmann-json"]["hashes"][0]["content"] == pins.nlohmann_sha256, "nlohmann/json sha256"),
        (pins.jsoncons_commit in by_ref["jsoncons"]["purl"], "jsoncons commit purl"),
        (pins.srell_commit in by_ref["srell"]["purl"], "srell commit purl"),
        ("Nozomu Katoo" in by_ref["srell"].get("supplier", {}).get("name", ""), "srell supplier"),
        ("Nozomu Katoo" in by_ref["srell"].get("author", ""), "srell author"),
        ("Nozomu Katoo" in by_ref["srell"].get("copyright", ""), "srell copyright author"),
        ("Unicode" in by_ref["srell"].get("copyright", ""), "srell Unicode notice"),
        (by_ref["catch2"]["version"] == pins.catch2_version, "Catch2 version"),
        (by_ref["json-schema-test-suite"]["version"] == pins.schema_suite_commit, "JSON Schema Test Suite commit"),
        (by_ref["nodejs"]["version"] == pins.node_version, "Node.js version"),
        (by_ref["mcp-client"]["version"] == pins.mcp_client.version, "MCP client version"),
        (by_ref["mcp-client"]["hashes"][0]["content"] == pins.mcp_client.sha512, "MCP client sha512"),
        (by_ref["mcp-inspector"]["version"] == pins.mcp_inspector.version, "MCP inspector version"),
        (by_ref["mcp-inspector"]["hashes"][0]["content"] == pins.mcp_inspector.sha512, "MCP inspector sha512"),
    ]
    for ok, label in assert_checks:
        if not ok:
            raise SbomError(f"CycloneDX pin consistency check failed: {label}")


def _write_json(path: pathlib.Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    rendered = json.dumps(data, indent=2, ensure_ascii=False) + "\n"
    path.write_text(rendered, encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate deterministic SPDX 2.3 and CycloneDX 1.5 SBOMs for Synapse MCP."
    )
    parser.add_argument(
        "--source-dir",
        type=pathlib.Path,
        required=True,
        help="Path to the Synapse MCP source repository root.",
    )
    parser.add_argument(
        "--output-dir",
        type=pathlib.Path,
        required=True,
        help="Directory where generated SBOM JSON files are written.",
    )
    parser.add_argument(
        "--format",
        choices=("spdx", "cyclonedx", "both"),
        default="both",
        help="SBOM format(s) to emit (default: both).",
    )
    parser.add_argument(
        "--validate",
        action="store_true",
        help="Validate emitted SBOM documents for schema, graph, and pin integrity.",
    )
    args = parser.parse_args(argv)

    try:
        pins = extract_pins(args.source_dir)
        emitted: list[pathlib.Path] = []

        if args.format in ("spdx", "both"):
            spdx_path = args.output_dir / f"synapse-mcp-{pins.project_version}.spdx.json"
            _write_json(spdx_path, build_spdx_2_3(pins))
            emitted.append(spdx_path)
            if args.validate:
                validate_spdx_document(
                    json.loads(spdx_path.read_text(encoding="utf-8")), pins
                )

        if args.format in ("cyclonedx", "both"):
            cdx_path = args.output_dir / f"synapse-mcp-{pins.project_version}.cdx.json"
            _write_json(cdx_path, build_cyclonedx_1_5(pins))
            emitted.append(cdx_path)
            if args.validate:
                validate_cyclonedx_document(
                    json.loads(cdx_path.read_text(encoding="utf-8")), pins
                )

        status = "validated" if args.validate else "generated"
        files_str = ", ".join(str(p) for p in emitted)
        print(
            f"SBOM {status} for synapse-mcp {pins.project_version} "
            f"(timestamp={pins.timestamp}): {files_str}"
        )
        return 0
    except SbomError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

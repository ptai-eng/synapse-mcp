# SkillSpector scan and finding review — 2026-10-29

**Scanner result: 85/100, CRITICAL, DO_NOT_INSTALL.** This is the unchanged automated assessment of source `184e406c75db840f67b7e2d250408ed133d71ce1`. Review found 199 false-positive matches for the alleged behavior and one real CI isolation limitation. The latter remains open; this report does not turn the scan into a security certification.

## Source, scanner and coverage

- Source: a `git archive` ZIP of the complete tracked tree at the SHA above, before this report and README update. It contains 97 files, including vendored JSON, CI, tests, dependency lockfile and documentation. Generated builds, installed development dependencies and untracked personal analysis are outside this source snapshot.
- Scanner: SkillSpector 2.3.11, local clean scanner checkout `c2d09df019e358d3dc12d980b82c798b87cb9f56`, Python 3.12, Windows. Static scan with `--no-llm`, no custom YARA rules, no baseline and zero suppressed findings.
- Scanner inventory: 95/95 selected components. Its built-in hidden-file rule omits `.gitignore` and `tests/interop/.node-version`; these were checked separately (ignore rules and the Node version pin). The inventory percentage is not semantic C++ coverage. C++ and `.mjs` files are labeled `other`, and `has_executable_scripts: false` must not be interpreted as absence of executable code.
- Original analysis: 202 matches before heuristic filtering, 200 retained report entries, `is_complete: false`, LLM analysis skipped. The log reports 14 internal deduplication groups; the JSON still lists all 200 retained entries. Counts below refer to those entries, not 200 independent vulnerabilities.
- The analyzer log reports no MCP manifest, so manifest-specific least-privilege/tool-poisoning checks were skipped. Five YARA rule files compiled, with no YARA findings. OSV lookups reported no known vulnerabilities for the two direct verifier packages, client 2.4.0 and Inspector 2.12.0, at scan time. This does not cover every transitive npm package or C++ dependency.

Scanning the full local worktree twice did not finish within the bounded observation period; both owned scan process chains were stopped. Inspection of the scanner's file walker showed recursive traversal before skip filtering, with no exclusion for `build/`. The Git archive scan completed and exited 1 because of its risk score, with a valid report; this exit is not a scanner crash. No rule was disabled to obtain that result.

## Automated severities and reviewed disposition

| Automated severity | Retained matches |
|---|---:|
| Critical | 0 |
| High | 55 |
| Medium | 143 |
| Low | 2 |

SkillSpector aggregates confidence-weighted severity contributions with diminishing returns per rule. Several High/Medium rule families can produce an overall Critical score without an individual Critical finding. We preserve that score rather than publishing an unofficial adjusted score.

| Rule | Matches | Location and reviewed evidence | Disposition |
|---|---:|---|---|
| PE5, High | 1 | `.github/workflows/ci.yml:31` really selects `--security-opt seccomp=unconfined` for `matrix.sanitizer == 'thread'`. | **Confirmed CI isolation limitation; retained, open hardening item.** |
| PE3, High | 52 | `tests/interop/package-lock.json`, lines 139–456: every match is the substring `keyring` in Inspector's dependency metadata/package names and URLs. Inspector 2.12.0 depends on `@napi-rs/keyring`; the file records versions, integrity hashes and platform packages. It does not read a credential file. | False positives for alleged credential access at these locations. This is not a security audit of the keyring implementation. |
| TM1, High | 2 | `cmake/TestDependencyProvenance.cmake:47,105`: regex `--no-?(?:verify\|check\|validate\|confirm\|protect\|safe)` matches the prefix of `git clone --no-checkout`. The fixture then checks out the commit and runs the provenance checker, including intentional tamper rejection. | False positives: delaying checkout does not disable certificate, authentication or provenance checks. |
| MP2, Medium | 142 | `include/nlohmann/json.hpp` (136), `include/synapse/detail/stdio_posix.hpp` (3), `include/synapse/detail/stdio_windows.hpp` (2), `include/synapse/transport.hpp` (1). Matches are indentation/macro continuation spacing, UTF-8 lookup-table repetitions, and the comment `fill the buffer` at JSON line 18747. | False positives for context-window stuffing; these locations are ordinary C++ source, not instructions to fill an agent's context. |
| EA2, Medium | 1 | `include/nlohmann/json.hpp:19685`: `auto deleter = ...` is matched as `auto delete`. The lambda deallocates one C++ object through allocator traits. | False positive for autonomous destructive decisions. |
| EA3, Low | 2 | `LICENSE:16` contains the MIT warranty phrase `NOT LIMITED TO`; `tasks/execution.md:156` records an authorized historical audit-scope extension. | False positives for an agent autonomously expanding its permissions. |

The full snippets, original severities, rule IDs and line numbers remain in the [machine report](evidence/skillspector-2026-10-29.json). The table covers all 200 retained entries. A false-positive decision is scoped to the behavior alleged at the matched location, not a claim that the surrounding component has no other defect.

## Confirmed CI limitation: PE5

The [workflow](../../.github/workflows/ci.yml) relaxes seccomp for the Linux TSan job so its child-scoped `setarch x86_64 -R` can use `personality(2)`. Disabling seccomp removes a container syscall filter; it is a real reduction in defense in depth. The finding does not by itself demonstrate a container escape or malicious SDK behavior.

The existing boundaries are a GitHub-hosted `ubuntu-24.04` job, a digest-pinned compiler image, `contents: read`, checkout with `persist-credentials: false`, and a condition limited to the `thread` sanitizer row. The YAML contains no user-supplied secrets or deployment credentials. Functional and ASan/UBSan rows do not get this option. These boundaries limit exposure but do not restore seccomp filtering, including when CI executes pull-request code.

Follow-up: evaluate a narrower seccomp configuration that allows the required personality operation, or a TSan runtime arrangement that works with the default filter. Validate the actual hosted sanitizer suite before replacing the current setting. This review documents the existing trade-off; it neither changes CI nor grants a new risk waiver. The option is not required by applications embedding Synapse and should not be copied to production.

### 2026-12-25 status update (v0.3.2 published — PE5 remediated and CI-verified)

The `v0.3.2` CI hardening release (CI hardening commit `c8fd7ad`, integrated at `f94f863`, tagged release commit `7b2cfb8` on `master`) removes `seccomp=unconfined` from [.github/workflows/ci.yml](../../.github/workflows/ci.yml) (`0` occurrences remain under `.github/`) and replaces it with a narrow checked-in seccomp profile at [.github/seccomp/tsan-personality.json](../../.github/seccomp/tsan-personality.json) (see [docs/releases/v0.3.2.md](../releases/v0.3.2.md)):

- **Narrow profile diff:** Built from Moby/Docker's default seccomp profile (`github.com/moby/profiles` tag `seccomp/v0.3.0`, commit `4b8214fc4971e06172938a1f1554ccff6647ee80`, `defaultAction: "SCMP_ACT_ERRNO"`, `defaultErrnoRet: 1` / `EPERM`), adding one `amd64` `personality` allow rule (`SCMP_ACT_ALLOW`, `index: 0`, `value: 262144` / `0x40000`, `SCMP_CMP_EQ`) for `PER_LINUX | ADDR_NO_RANDOMIZE` alongside Docker default's existing `{0, 8, 131072, 131080, 4294967295}` values (60 to 61 syscall blocks; zero other syscall rules added or relaxed).
- **Workflow isolation and enforcement checks:** `Linux GCC 14.4 / none` and `Linux GCC 14.4 / address-undefined` remain on job-level `container:` with no custom seccomp options (Docker default seccomp). `Linux GCC 14.4 / thread` checks out with `persist-credentials: false`, installs locked npm verifiers, runs a fail-closed host Python check on `.github/seccomp/tsan-personality.json`, and launches the digest-pinned `gcc:14.4.0@sha256:435c3cbc2ad1c25fbc1684c367808ff0ca2035a1bed56734a40165ab5cd7e3bd` container with `--security-opt seccomp=<profile>` and `--security-opt no-new-privileges:true`, mounting only `$GITHUB_WORKSPACE` and the pinned Node directory at `/opt/synapse-node:ro`. Inside the container, `build/ci/seccomp-verify` asserts `/proc/self/status` shows `Seccomp=2` and `NoNewPrivs=1`, confirms `personality(0x400000)`, `personality(0x440000)`, and `SYS_keyctl` fail with `EPERM`, confirms `setarch x86_64 -R` observes `0x40000`, and proceeds to CMake's TSan `std::thread` runtime probe.
- **Local verification evidence and limits:** No native Linux Docker daemon was available in WSL2 (`/usr/bin/docker` and the native Docker daemon socket were absent), so live Docker container execution did not run locally. Independent native `libseccomp.so.2.6.0` BPF verification on Linux `6.18.33.1-microsoft-standard-WSL2` (`amd64`, Docker default 14 capabilities) verified both necessity and sufficiency: under Moby's 404-rule default profile, `setarch x86_64 -R true` failed with `EPERM` (exit 1); under the 405-rule `.github/seccomp/tsan-personality.json` profile, `setarch x86_64 -R true` exited 0, extracted `seccomp-verify` passed (`Seccomp=2`, `NoNewPrivs=1`, `current_personality=0x0` default and `0x40000` under `setarch x86_64 -R`; failed closed with `exit=2` without seccomp), 8/8 negative controls (`unshare(CLONE_NEWUSER)`, `unshare(CLONE_NEWNS)`, `mount`, `reboot`, `kexec_load`, `keyctl`, `personality(0x400000)`, and `personality(0x440000)`) returned `-1` / `EPERM`, a GCC `-fsanitize=thread` C++23 `std::thread` binary passed (`tsan_thread_ok=1`), and Node `v24.22.1` ran cleanly under the 405-rule filter with `setarch x86_64 -R`.
- **Integrated SkillSpector re-scan (`v2.3.11`, Linux native, `--no-llm --format json`):** On a `git archive` ZIP of integrated checkpoint `f94f863` (archive SHA-256 `d2513285eed9c4e5a8917efa8357157fc343c4144c35dd25e081430f3985f8b7`, 105 components, `has_executable_scripts: false`, `is_complete: false`), `.github/seccomp/tsan-personality.json` produced `0` findings and `PE5` in `.github/workflows/ci.yml` dropped from `1` to `0` (non-doc code/CI totals before `7dc679b` -> after `f94f863`: `200 -> 200`, High `55 -> 54`, Medium `143 -> 144`, Low `2 -> 2`; zero new real findings). One new Medium false positive (`RP1`) appeared at `.github/workflows/ci.yml:368` on the container launch command passing `"${DOCKER_ARGS[@]}"` before `gcc:14.4.0@sha256:435c3cbc...`, because SkillSpector's regex checks only the first token after the run subcommand instead of the literal `@sha256:` image digest on the same line.
- **Hosted CI verification (passed):** [CI run 51808424414](https://github.com/ptai-eng/synapse-mcp/actions/runs/51808424414) on release commit `7b2cfb835a12e6d96215cbacbfd9bcad57caf6ef` (annotated tag [v0.3.2](https://github.com/ptai-eng/synapse-mcp/releases/tag/v0.3.2)) passed all four jobs, including live Docker narrowed-seccomp execution on `Linux GCC 14.4 / thread` (`seccomp-verify.log`: `Seccomp=2`, `NoNewPrivs=1`, `personality(0x400000)`, `personality(0x440000)`, and `SYS_keyctl` returning `-1` / `EPERM`, `setarch x86_64 -R` observing `0x40000`, and 126/126 CTest cases passing). A follow-up SkillSpector `v2.3.11` scan of `7b2cfb8` (archive SHA-256 `a1627f25d972a67b8921a2b9cbab38e18c78b7647eb27ccc294f13b252a4def0`) confirmed the same non-doc counts (`PE5: 1 -> 0`). PE5 in `.github/workflows/ci.yml` is closed for `v0.3.2`.

## Reproduction and evidence integrity

With the scanner version and commit above installed, run from a Synapse checkout in PowerShell. Use a new output directory for a repeat; the example creates review artifacts only.

```powershell
$scanDir = Join-Path ([IO.Path]::GetTempPath()) ('synapse-scan-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory $scanDir | Out-Null
git archive --format=zip --output="$scanDir/source.zip" 184e406c75db840f67b7e2d250408ed133d71ce1
if ($LASTEXITCODE -ne 0) { throw 'Source archive failed' }
skillspector scan "$scanDir/source.zip" --no-llm --verbose --format json --output "$scanDir/report.json"
# Exit 1 with a valid report is expected for the recorded high aggregate score.
```

Original run used `uv --project <local-SkillSpector-checkout> run --python 3.12 skillspector` as the launcher. OSV data and scanner changes can change future results; reproduce the pinned source/scanner and compare findings, not just scores.

- Source ZIP SHA-256: `349f859309636b037a8e6075be4d0551c8cad111dc3786d67e732cfca2be83e9`.
- Original local JSON SHA-256: `b2ca9b273f489c906840e8f3f7fa107324a6b8b532d8d6039187e1908348048b`.
- The retained public JSON changes only `skill.source` from a temporary absolute extraction path to `git-archive:184e406c75db840f67b7e2d250408ed133d71ce1`. All finding objects, severities, score and completeness fields are unchanged. Serialization/line endings differ, so the original JSON hash is not the public file's hash.
- Original JSON, verbose log and source ZIP remain in ignored `build/execution/recheck-20261029-*`. No suppression file was created.

Runtime test results are recorded separately in the [M1 recheck](../verification/recheck-2026-10-29.md). Passing those tests complements source review; it does not cancel a scanner finding or prove absence of all vulnerabilities.

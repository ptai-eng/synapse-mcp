# Lộ trình Synapse MCP — Bản chốt v3 (`v0.3.1` → `v1.0.0+`)

Lộ trình đã qua 2 vòng rà soát phản biện chéo mô hình và bám chặt [constitution.md](.specify/memory/constitution.md) cùng các quyết định đã chốt:

- **MCP `2026-07-28`** triển khai sau khi bề mặt `2025-11-25`, executor và transport concept đã hoàn chỉnh.
- **Giữ chặt server-first:** `synapse::mcp_client` chỉ triển khai sau `v1.0` dưới dạng target cộng thêm.
- **HTTP opt-in** thiết kế một lần duy nhất **sau** `2026-07-28` để hỗ trợ sạch cả 2 kỷ nguyên mà không phải đập làm lại.
- **Cập nhật liên tục:** bất kỳ phiên bản nào hoàn thành đều phải cập nhật **Bảng theo dõi tiến độ** bên dưới ngay trong bước đóng release.

---

## Bảng theo dõi tiến độ (Release Ledger)

> [!NOTE]
> Quy ước cập nhật: khi bắt đầu một phiên bản đổi trạng thái sang `In Progress`; khi xong toàn bộ Exit Gate và chốt release thì cập nhật `Done`, ngày hoàn thành, tag/commit và link tài liệu release/verification.

| Phiên bản | Trọng tâm | ADR | Breaking API? | Cỡ | Trạng thái | Tag / Evidence |
| :--- | :--- | :---: | :---: | :---: | :---: | :--- |
| **`v0.3.0`** | M1 Native Stdio Foundation (`2025-11-25`) | `001`–`004` | *(M1 baseline)* | — | **Done** (2026-10-30) | `v0.3.0` (`eb28240`), [release](docs/releases/v0.3.0.md) |
| **`v0.3.1`** | Core Correctness Patch (0 Hz idle, callback stack, CRLF, schema pointers, cursor `-32602`, deprecate v0.2) | *(ADR-002)* | Không | S | **Done** (2026-12-25) | `v0.3.1` (`507c764`), [release](docs/releases/v0.3.1.md), [CI](https://github.com/ptai-eng/synapse-mcp/actions/runs/51801950027) |
| **`v0.3.2`** | CI Hardening (TSan seccomp profile hẹp) | — | Không | S | **Done** (2026-12-25) | `v0.3.2` (`7b2cfb8`), [release](docs/releases/v0.3.2.md), [CI](https://github.com/ptai-eng/synapse-mcp/actions/runs/51808424414) |
| **`v0.4.0`** | Packaging (`find_package`, offline), Linux Clang + Release (+ macOS probe), Shift-Left Security, Policies, `schema_catalog` | `ADR-005` | Rất nhỏ *(không install experimental)* | M | **Done** (2026-12-26) | `v0.4.0` (`8602e43`), [ADR-005](docs/decisions/0005-packaging-platforms-security-policy.md), [release](docs/releases/v0.4.0.md), [CI](https://github.com/ptai-eng/synapse-mcp/actions/runs/51909409482) |
| **`v0.5.0`** | Rich MCP `2025-11-25` Static Surface (`outputSchema`, rich content, icons, `request_context` v2, RFC 6570, `completion`, static pagination) | `ADR-006` | Nhẹ *(mở rộng result/context)* | M–L | **Done** (2026-12-27) | `v0.5.0` (`8fc5587`), [ADR-006](docs/decisions/0006-rich-static-surface.md), [verification](docs/verification/v0.5.0.md), [release](docs/releases/v0.5.0.md), [CI](https://github.com/ptai-eng/synapse-mcp/actions/runs/52051360444) |
| **`v0.6.0`** | Server Notifications & Dynamic Capabilities (`progress`, `logging/setLevel`, snapshot-swap `list_changed`, `resources/subscribe` + era mapping) | `ADR-007` | Nhẹ *(supersede frozen registry)* | M | **Done** (2026-12-28) | `v0.6.0` (`ea1b370`), [ADR-007](docs/decisions/0007-notifications-and-dynamic-capabilities.md), [verification](docs/verification/v0.6.0.md), [release](docs/releases/v0.6.0.md), [migration](docs/migration/v0.5-to-v0.6.md), [CI](https://github.com/ptai-eng/synapse-mcp/actions/runs/52277180991) |
| **`v0.7.0`** | Pluggable Executors (`manual_executor`, bounded thread pool), Per-Tool Policy/Deadlines, Benchmarked Perf (`frame_sink`), Observer Hook | `ADR-008` | Nhẹ *(options/hooks)* | M | **In Progress** | [ADR-008](docs/decisions/0008-executors-policies-observer-perf.md) |
| **`v0.8.0`** | Formal C++23 `synapse::transport` Concept, Decoupled Router, In-Memory Transport, Conformance Suite | `ADR-009` | Vừa *(chuẩn hóa transport)* | M | Planned | — |
| **`v0.9.0`** | MCP `2026-07-28` Stateless & Dual-Era (`server/discover`, `_meta`, Extensions + `tasks`, continuation MRTR) | `ADR-010` | Vừa *(era mode + continuation)* | L | Planned | — |
| **`v0.10.0`** | Local Streamable HTTP Opt-in (`synapse::mcp_http` cho cả 2 kỷ nguyên + HTTP threat model & fuzzer) | `ADR-011` | Cộng thêm *(target riêng)* | M | Planned | — |
| **`v0.11.0`** | API Freeze, Remove Deprecated Experimental Headers, Threat Model tổng & RC (`rc.1..N`) | — | Chỉ gỡ mục đã deprecated ≥1 minor | M | Planned | — |
| **`v1.0.0`** | Production Stable LTS (SemVer 2.0, vcpkg/Conan, offline tarball, full docs) | — | **Đóng băng (`1.x`)** | S | Planned | — |
| **`v1.1+`** | Additive only: `v1.1` C++ Client + `process_transport`; `v1.2` C++23 Modules + C ABI `synapse_c`; `v1.3` MCP Apps / OTel; `v1.4` PMR/arena | — | Không | — | Future | — |

---

## Nguyên tắc bất biến

1. **Core `synapse::mcp` là header-only C++23.** HTTP stack, client runtime và framework luôn là target opt-in tách riêng.
2. **Server-first.** Không có tính năng client nào nằm trên đường găng của `0.x`.
3. **SemVer kỷ luật:**
   - **Patch (`0.x.y`)**: chỉ sửa bug, hardening, docs/CI — **0 tính năng mới, 0 breaking change**.
   - **Minor (`0.4`–`0.10`)**: mỗi minor gắn với **1 ADR** (ghi rõ điều khoản nào của ADR cũ bị thay thế nếu có).
   - **Freeze (`0.11`)**: không thêm tính năng, không có breaking change mới — chỉ gỡ những mục đã đánh dấu `[[deprecated]]` tối thiểu 1 minor trước.
4. **Shift-left bảo mật:** mọi parser mới nhận dữ liệu không tin cậy phải đi kèm fuzz harness *trong chính phiên bản* đưa parser đó vào.
5. **Đo trước khi tối ưu (Hiến pháp §5):** không công bố hiệu năng và không tối ưu hóa sớm khi chưa có baseline benchmark tái lập được.
6. **Era mapping:** mọi tính năng có trạng thái thêm vào trước `v0.9` phải ghi sẵn trong ADR cách ánh xạ sang `2026-07-28` (stateless).
7. **Ledger sống:** xong phiên bản nào → cập nhật ngay trạng thái, ngày, tag/commit và bằng chứng vào `ROADMAP.md`.

```mermaid
flowchart LR
    v030["v0.3.0\nM1 Baseline"] --> v031["v0.3.1\nCore Patch"]
    v031 --> v032["v0.3.2\nCI Seccomp"]
    v032 --> v040["v0.4.0\nPackaging + Clang + Fuzz"]
    v040 --> v050["v0.5.0\nRich Static 2025-11-25"]
    v050 --> v060["v0.6.0\nNotifications + Dynamic"]
    v060 --> v070["v0.7.0\nExecutors + Perf"]
    v070 --> v080["v0.8.0\nTransport Concept"]
    v080 --> v090["v0.9.0\nMCP 2026-07-28"]
    v090 --> v0100["v0.10.0\nHTTP Opt-in (2 Eras)"]
    v0100 --> v0110["v0.11.0\nAPI Freeze + RC"]
    v0110 --> v100["v1.0.0\nStable LTS"]
    v100 --> v1x["v1.1+\nClient, Modules, C ABI"]
```

---

## Chi tiết từng phiên bản

### `v0.3.1` — Core Correctness Patch *(S — 0 breaking change)*
- Bỏ polling 1 kHz khi idle trong [join_until](include/synapse/transport.hpp#L241-L272): ngủ thuần `changed_.wait` / `wait_until(*deadline)` khi `!closing_`, giữ chu kỳ retry 1 ms chỉ khi `closing_`; kiểm chứng bằng test hook đếm vòng lặp (`SYNAPSE_STDIO_TRANSPORT_TEST_HOOKS`).
- Nâng `stdio_transport::callback_scope` ([transport.hpp:176-189](include/synapse/transport.hpp#L176-L189)) lên linked-list stack giống `server::callback_scope` để chặn deadlock khi nested callback gọi `wait()` lên transport ngoài.
- Chuẩn hóa dấu ngắt dòng `\r\n` (CRLF) trong [read_loop](include/synapse/transport.hpp#L314-L360) bằng trạng thái `pending_cr`: dòng trống `\r\n` được bỏ qua gọn, `\r` của `\r\n` không ăn vào `max_frame_bytes`, đồng thời dòng chỉ có khoảng trắng (`"   \n"`) vẫn trả `-32700 Parse error`.
- Đưa `instance_pointer` / `schema_pointer` đã sanitize (giới hạn `<= 256` bytes/pointer trong `diagnostic_pointer`) vào **nội dung text của `result.content[0].text` (`result.isError: true`)** khi `tools/call` sai schema — giữ đúng hợp đồng tool execution error của M1, đi qua `policy_.filter(...)` và tuyệt đối không lộ giá trị raw.
- Từ chối mọi `cursor` được truyền vào 4 lệnh `*/list` chưa phân trang bằng `-32602` theo đúng đặc tả MCP `2025-11-25`.
- Gắn `[[deprecated]]` kèm cảnh báo lỗi treo đã biết lên 3 header experimental v0.2 (`client.hpp`, `process_transport.hpp`, `sse_transport.hpp`); chuyển `simple_client` sang option opt-in `SYNAPSE_MCP_BUILD_EXPERIMENTAL_EXAMPLES` (mặc định `OFF`).
- **Exit gate:** Windows 118/118, Linux 117/117 + toàn bộ regression test mới (mỗi test phải đỏ trên `v0.3.0` trước khi sửa), ASan/UBSan/TSan xanh; cập nhật `ROADMAP.md` & `docs/releases/v0.3.1.md`.

### `v0.3.2` — CI Hardening *(S — 0 breaking change)*
- Gỡ tùy chọn `seccomp=unconfined` trên job Linux TSan trong [ci.yml](.github/workflows/ci.yml), thay bằng seccomp profile hẹp [tsan-personality.json](.github/seccomp/tsan-personality.json) (dựa trên Moby/Docker default `seccomp/v0.3.0`, chỉ bổ sung `personality(2)` với `PER_LINUX | ADDR_NO_RANDOMIZE` = `0x40000` trên `amd64`), chạy container `gcc:14.4.0@sha256:...` kèm `--security-opt no-new-privileges:true` và kiểm tra cưỡng chế positive/negative trong container (`build/ci/seccomp-verify`).
- **Exit gate (đã đạt 2026-12-25):** [CI run 51808424414](https://github.com/ptai-eng/synapse-mcp/actions/runs/51808424414) trên commit phát hành `7b2cfb8` đạt 4/4 job (gồm `Linux GCC 14.4 / thread` chạy Docker thật với `Seccomp=2`, `NoNewPrivs=1`, 3/3 negative control `EPERM`, `setarch x86_64 -R` đạt `0x40000`, 126/126 CTest pass); đã gắn tag `v0.3.2`, phát hành [GitHub Release](https://github.com/ptai-eng/synapse-mcp/releases/tag/v0.3.2) và chốt trạng thái trong [skillspector-2026-10-29.md](docs/security/skillspector-2026-10-29.md) cùng [v0.3.2.md](docs/releases/v0.3.2.md).

### `v0.4.0` — Packaging, Nền tảng, Shift-Left Security & Chính sách *(M — ADR-005)*
- **CMake Packaging:** `install()` + `CMakePackageConfigHelpers` (`find_package(synapse_mcp CONFIG REQUIRED)`) + `FetchContent`. **Không cài đặt 3 header experimental v0.2.**
- **Offline / Air-gapped Bundle:** hỗ trợ nạp nguồn cục bộ cho `jsoncons`/`SRELL` nhưng vẫn chạy đủ kiểm tra SHA-256 preimage/postimage; tự gom third-party notices (MIT + BSL-1.0 + BSD-2-Clause + Unicode).
- **Ma trận build & nền tảng:**
  - Bổ sung **Linux Clang** (chốt phiên bản & stdlib cụ thể) và cấu hình **Release** (`-O2`/`/O2`).
  - **macOS (AppleClang) có cổng kiểm tra:** chỉ cam kết hỗ trợ sau khi probe biên dịch `<stop_token>` và `<expected>` đạt.
- **Shift-left bảo mật (dựa trên job Linux Clang vừa thêm):**
  - Fuzz harness (`libFuzzer`) cho `stdio_transport` framing, `message_decoder`, và RFC 3986 URI validator. PR chạy **seed-corpus regression replay + smoke 30–60s**; fuzz sâu chạy trên scheduled/nightly workflow.
  - Baseline `clang-tidy` và sinh SBOM (SPDX/CycloneDX).
- **Ergonomics:** mở API truyền `schema_catalog` công khai khi đăng ký tool (dùng chung `$ref` giữa nhiều tool).
- **Chính sách khóa cứng trong ADR-005:**
  - Phiên bản compiler tối thiểu được hỗ trợ.
  - Chính sách deprecation: giữ tối thiểu 1 minor trước khi xóa.
  - Chính sách **single-ODR-domain** cho header-only C++ core (không dùng `inline namespace v0_x` nửa vời vì shared `nlohmann`/`jsoncons`; bài toán cách ly ABI giữa nhiều plugin giao cho `synapse_c` ở `v1.2`).
- **Exit gate (đã đạt 2026-12-26):** [CI run 51909409482](https://github.com/ptai-eng/synapse-mcp/actions/runs/51909409482) trên commit phát hành `8602e43` đạt **6/6 job xanh** (`Linux GCC 14.4` none/address-undefined/thread với narrow seccomp, `Linux Clang 19 / Debug + Release + Security` gồm Docker `--network none` offline, 3x30s `libFuzzer` smoke, `clang-tidy-19 --warnings-as-errors=*`, SBOM SPDX 2.3 + CycloneDX 1.5; `Windows 2022 / VS 14.44 / SDK 26100` Debug + Release + `find_package`; `macOS AppleClang / C++23 Probe` ghi nhận trung thực AppleClang 17.0.0 / `libc++ 190102` `EXPECTED=PASS`, `STOP_TOKEN=FAIL` → `UNSUPPORTED`); kiểm chứng độc lập Phase 2 cục bộ đạt 139/139 trên cả Debug, Release (`-O2 -Wall -Wextra -Wpedantic`, 0 cảnh báo), ASan/UBSan và TSan cùng SkillSpector `PE5 = 0` trong `.github/`. Đã gắn annotated tag `v0.4.0` và phát hành [GitHub Release](https://github.com/ptai-eng/synapse-mcp/releases/tag/v0.4.0) kèm SBOM; chi tiết tại [v0.4.0.md](docs/releases/v0.4.0.md).

### `v0.5.0` — Rich MCP `2025-11-25` Static Surface *(M–L — ADR-006)*
> *Giữ nguyên 100% bất biến **frozen registry sau `start()`** của M1 — tập trung hoàn chỉnh mô hình dữ liệu và discovery mà chưa tăng rủi ro concurrency.*
- **Structured Outputs & Rich Content:**
  - `outputSchema` và `structuredContent` cho tools (tái sử dụng validator 2020-12 + `schema_catalog` từ `v0.4`).
  - Nhiều content block (`text`, binary/base64 `image`/`audio` có giới hạn dung lượng & kiểm tra MIME, embedded resource), blob resource.
  - Metadata đầy đủ: `title`, `icons`, tool annotations (`readOnlyHint`, `destructiveHint`, `idempotentHint`, `openWorldHint`).
- **Thiết kế `request_context` v2 một lần duy nhất:** bổ sung cấu trúc mở rộng sẵn chỗ cho cancellation, deadline, progress sink và log sink (không phá `request_context` hai lần giữa `v0.5` và `v0.6`/`v0.7`).
- **Templates, Completion & Static Pagination:**
  - Đăng ký & khớp URI Template (RFC 6570) cho `resources/templates/list` và `resources/read`.
  - Hỗ trợ `completion/complete`.
  - Phân trang thật (`cursor` / `nextCursor`) trên thứ tự tĩnh đã đóng băng; cursor sai trả `-32602`.
- **Exit gate (đã đạt 2026-12-27):** [CI run 52051360444](https://github.com/ptai-eng/synapse-mcp/actions/runs/52051360444) trên commit phát hành `8fc5587` đạt **6/6 job xanh** (`Linux GCC 14.4` none/address-undefined/thread với narrow seccomp 168/168; `Linux Clang 19 / Debug + Release + Security` gồm 168/168 Debug & Release, Docker `--network none` offline, `5x30s` live `libFuzzer` 0 crash qua `10,143,135` lượt gồm `uri_template` và `cursor_codec`, `clang-tidy-19 --warnings-as-errors=*` 8/8 TU, SBOM SPDX 2.3 + CycloneDX 1.5; `Windows 2022 / VS 14.44 / SDK 26100` 169/169 Debug & Release + `find_package`; `macOS AppleClang / C++23 Probe` ghi nhận trung thực `Darwin 24.6.0`, `AppleClang 17.0.0.17000013` / `libc++ 190102` `EXPECTED=PASS`, `STOP_TOKEN=FAIL` → `UNSUPPORTED`); kiểm chứng độc lập cục bộ đạt 168/168 trên Debug, Release (`0` cảnh báo), ASan+UBSan, TSan, Draft 2020-12 `1,302/1,302` (`0` skip), `find_package`, offline `:ro` + 4/4 tamper control, SkillSpector `PE5 = 0` trong `.github/`, và transcript đa host có kiểm tra positive/negative (`@modelcontextprotocol/client` `2.4.0`, MCP Inspector `2.12.0` CLI có khai báo chung họ TS SDK `2.3.1`, và Official Python MCP SDK `mcp` `2.4.1` độc lập ngôn ngữ). Đã gắn annotated tag `v0.5.0` và phát hành [GitHub Release](https://github.com/ptai-eng/synapse-mcp/releases/tag/v0.5.0) kèm SBOM; chi tiết tại [v0.5.0.md](docs/releases/v0.5.0.md) và [verification/v0.5.0.md](docs/verification/v0.5.0.md).

### `v0.6.0` — Server Notifications & Dynamic Capabilities *(M — ADR-007)*
> *ADR-007 chính thức supersede điều khoản "frozen registry sau `start()`" của ADR-002 và ghi rõ **bảng Era Mapping** sang `2026-07-28`.*
- **Server → Client Notifications:**
  - `notifications/progress` gắn với `progressToken` trong `request_context`.
  - `notifications/message` + `logging/setLevel` với lọc mức log có kiểm soát.
- **Dynamic Registry & Subscriptions:**
  - Cập nhật danh mục lúc đang chạy bằng **immutable snapshot-swap** (reader/worker không khóa lẫn nhau), phát `notifications/*/list_changed` có kiểm soát.
  - Cursor phân trang mã hóa kèm `registry_generation`; cursor thuộc thế hệ cũ trả `-32602`.
  - `resources/subscribe`, `resources/unsubscribe` và `notifications/resources/updated`.
- **Bảng Era Mapping bắt buộc trong ADR-007:** chỉ rõ hành vi tương đương hoặc tắt tường minh của `logging/setLevel` và `resources/subscribe` khi chạy chế độ stateless `2026-07-28`.
- **Exit gate (đã đạt 2026-12-28):** [CI run 52277180991](https://github.com/ptai-eng/synapse-mcp/actions/runs/52277180991) trên commit phát hành `ea1b370` đạt **6/6 job xanh** (`Linux GCC 14.4` none/address-undefined/thread với narrow seccomp 177/177; `Linux Clang 19 / Debug + Release + Security` gồm 177/177 Debug & Release, Docker `--network none` offline, `6x30s` live `libFuzzer` 0 crash qua `8,417,107` lượt gồm `notification_codec`, `clang-tidy-19 --warnings-as-errors=*` 9/9 TU, SBOM SPDX 2.3 + CycloneDX 1.5; `Windows 2022 / VS 14.44 / SDK 26100` 178/178 Debug & Release + `find_package`; `macOS AppleClang / C++23 Probe` ghi nhận trung thực `Darwin 24.6.0`, `AppleClang 17.0.0.17000013` / `libc++ 190102` `EXPECTED=PASS`, `STOP_TOKEN=FAIL` → `UNSUPPORTED`); kiểm chứng độc lập cục bộ trên `132a83c` đạt `177/177` CTest (`0` cảnh báo) trên Release `-O2`, Debug, ASan+UBSan và TSan (`setarch x86_64 -R`, `0` race, `tsan_stress` `0.25s`), Draft 2020-12 `1,302/1,302` (`0` skip), `6/6` `synapse.fuzz.replay.*`, `find_package(synapse_mcp 0.6.0)` relocatable (`0.7.0` rejected), offline `unshare -r -m -n` `:ro` + `4/4` tamper control, SBOM `0.6.0` byte-identical, SkillSpector `PE5 = 0` trong `.github/`, và interop đa host (`@modelcontextprotocol/client` `2.4.0`, MCP Inspector `2.12.0` CLI, Python `mcp` `2.4.1`, `25/25` negative checker controls). Đã gắn annotated tag `v0.6.0` và phát hành [GitHub Release](https://github.com/ptai-eng/synapse-mcp/releases/tag/v0.6.0) kèm SBOM; chi tiết tại [verification/v0.6.0.md](docs/verification/v0.6.0.md), [v0.6.0.md](docs/releases/v0.6.0.md) và [v0.5-to-v0.6.md](docs/migration/v0.5-to-v0.6.md).

### `v0.7.0` — Pluggable Executors, Per-Tool Policies & Benchmarked Perf *(M — ADR-008)*
- **Benchmark Baseline trước khi sửa (Hiến pháp §5):** bộ micro-benchmark tái lập được đo throughput, p99 latency, RAM peak ở biên 1 MiB, và CPU/wakeup khi idle trên nền `v0.6`.
- **Mô hình Executor linh hoạt:**
  - Giữ single-worker [owned_executor.hpp](include/synapse/detail/owned_executor.hpp) làm mặc định an toàn.
  - Thêm **`manual_executor` (`poll_one()` / `drain()`)** cho ứng dụng GUI/game-loop (Win32, Qt, SDL, ImGui, CAD kernel).
  - Thêm **`thread_pool_executor` có giới hạn** kèm thuộc tính concurrency theo tool (`exclusive` vs `concurrent`).
- **Policy chi tiết & Observer Hook:**
  - Token bucket rate-limit, concurrency cap và cooperative deadline theo từng tool.
  - **Observer/telemetry hook** công khai (zero-overhead khi bỏ trống), lúc này mô hình vòng đời + notification + executor đã ổn định hoàn toàn.
- **Tối ưu có đo đạc & Differential Oracle:**
  - Thay `nlohmann::json(text).dump()` trong `valid_text` ([server_policy.hpp:64-69](include/synapse/detail/server_policy.hpp#L64-L69)) bằng bộ kiểm UTF-8 zero-alloc kèm **differential oracle test** đối chiếu 100% với `nlohmann::json::dump()`.
  - Converter `nlohmann::json → jsoncons::json` trực tiếp trong `schema_validator.hpp` (bỏ `dump()` → `parse()`, kèm differential oracle test).
  - Encode response 1 pass qua **seam nội bộ `frame_sink`** (chưa public, không dính chặt stdio).
- **Đánh giá lại `jsoncons` upstream:** kiểm tra bản `jsoncons` mới nhất thời điểm đó; chỉ nâng cấp/thu hẹp bề mặt 7 file patch ([ADR-004](docs/decisions/0004-schema-qualification-corrections.md)) nếu giữ trọn `1,302/1,302` case (0 skip) kể cả Unicode property escapes.
- **Exit gate:** TSan stress ≥ 8 worker, `10^5` request kèm 10% bị cancel, 0 race; báo cáo benchmark trước/sau; ví dụ `manual_executor` chạy thật.

### `v0.8.0` — Formal Transport Concept & Decoupled Protocol Router *(M — ADR-009)*
- Chuẩn hóa C++23 `synapse::transport` concept xây trực tiếp trên seam `frame_sink` của `v0.7` (không làm lại pipeline encode).
- Tách sạch core protocol router khỏi `stdio_transport`.
- Cung cấp **`in_memory_transport`** chính thức cho kiểm thử và nhúng in-process.
- Tích hợp MCP official conformance suite (nếu sẵn có tại thời điểm đó) vào CI.
- **Exit gate:** Toàn bộ bộ test hành vi server chạy y hệt trên cả `stdio_transport` lẫn `in_memory_transport`; interop official client xanh.

### `v0.9.0` — MCP `2026-07-28` Stateless & Dual-Era Engine *(L — ADR-010)*
- **Stateless `2026-07-28` Engine:**
  - `server/discover` bắt buộc, xác thực `_meta` theo từng request (`protocolVersion`, `clientInfo`, `clientCapabilities`), xử lý request tự mô tả không cần handshake `initialize`/`initialized` hay session state.
  - **Era Policy tường minh:** `legacy_2025_11_25`, `modern_2026_07_28`, hoặc `dual` có kiểm soát — không bao giờ đoán ngầm hay tự hạ phiên bản.
- **Extensions Framework & Tasks:**
  - Đăng ký extension theo định danh chuẩn; triển khai extension `tasks` (`tasks/get`, `tasks/update`, cooperative cancel) ánh xạ thẳng lên hệ executor của `v0.7`.
- **Reverse Interaction & MRTR (Multi Round-Trip Requests):**
  - Thiết kế **mô hình continuation / multi-step outcome** tương thích tự nhiên với stateless MRTR (không ép hàm blocking giả trung lập lên worker thread); chốt chữ ký C++ dựa trên văn bản spec `2026-07-28` chính thức khi viết ADR-010.
  - Áp dụng bảng Era Mapping từ ADR-007 cho `logging/setLevel` và `resources/subscribe`.
- **Exit gate:** Ma trận interop chạy đủ cả legacy mode (`2025-11-25`) và modern mode (`2026-07-28`) trên stdio/in-memory với transcript chứng cứ; fuzz harness cho parser `_meta` và continuation token.

### `v0.10.0` — Local Streamable HTTP Opt-in cho cả 2 kỷ nguyên *(M — ADR-011)*
- Target tùy chọn **`synapse::mcp_http`** (nằm hoàn toàn ngoài core `synapse::mcp` theo Hiến pháp §2):
  - Giao diện bring-your-own-HTTP + adapter loopback nhẹ mặc định chỉ bind `127.0.0.1` / `::1`.
  - Hỗ trợ sạch cả 2 kỷ nguyên từ ngày đầu: session layer (`Mcp-Session-Id`) chỉ kích hoạt ở chế độ legacy `2025-11-25`, chạy hoàn toàn stateless ở `2026-07-28`.
  - Kiểm tra `Origin`/`Host` chống DNS rebinding, hook Bearer/OAuth rõ ràng.
- **Exit gate:** Tài liệu **HTTP Threat Model**; fuzz harness cho HTTP header/origin/framing parser; interop official client qua Streamable HTTP trên cả 2 kỷ nguyên; ASan/UBSan/TSan xanh.

### `v0.11.0` — Pre-1.0 API Freeze & Release Candidates *(M — không thêm tính năng)*
- **0 tính năng mới, 0 breaking change mới:** chỉ xóa các mục đã đánh dấu `[[deprecated]]` tối thiểu 1 minor trước (gỡ hẳn 3 header experimental v0.2 và `simple_client` cũ khỏi repo).
- Rà soát nhất quán toàn bộ tên gọi, struct options (tương thích designated initializers C++20/23), mã lỗi và tài liệu Threat Model tổng (stdio + HTTP).
- Chuỗi `v0.11.0-rc.1 .. rc.N`:
  - Fuzz tích lũy ≥ 24 giờ/target, coverage ổn định.
  - Soak test 72 giờ liên tục trên ma trận OS được hỗ trợ.
  - 0 bug P0/P1.

### `v1.0.0` — Production Stable LTS *(S)*
- Cam kết **SemVer 2.0 nghiêm ngặt** cho toàn bộ public API dưới `include/synapse/`, các target CMake, mã lỗi và ngữ nghĩa lifecycle/shutdown.
- Phân phối qua `find_package`, `FetchContent`, `add_subdirectory`, **vcpkg** / **Conan** và tarball offline kèm đầy đủ license notices + SBOM.
- Bộ tài liệu hoàn chỉnh: Quick Start, Nhúng vào CLI/Daemon/GUI, Security & Policy Hardening, Custom Transport/Executor, Migration Guide `v0.3 → v1.0`.

### `v1.1+` — Mở rộng cộng thêm (100% Additive, không phá `1.x`)
| Phiên bản | Nội dung |
| :--- | :--- |
| **`v1.1.0`** | Target opt-in **`synapse::mcp_client`** + **`process_transport`** viết lại từ đầu theo chuẩn sở hữu M1 (không còn `.detach()`, sửa dứt điểm `int64_t`/`uint64_t`, buffered I/O, quote tham số Windows an toàn, interop 2 chiều) |
| **`v1.2.0`** | Tùy chọn **C++23 Modules** (`import synapse.mcp;`) + **C ABI (`synapse_c`)** giải quyết cách ly ABI đa plugin/đa ngôn ngữ (C, Rust, Zig) |
| **`v1.3.0`** | Helper cho hệ sinh thái MCP Extensions (MCP Apps UI resources, adapter OpenTelemetry/Prometheus opt-in) |
| **`v1.4.0`** | Tối ưu cấp phát nâng cao (PMR/arena allocators trên hot path — chỉ thực hiện nếu benchmark chứng minh lợi ích thực tế) |

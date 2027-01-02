#!/usr/bin/env python3
"""Independent Python MCP SDK (mcp) interop verification harness for Synapse MCP v0.6.0.

Exercises the native_status server binary over stdio using the official Python
MCP SDK (ClientSession + stdio_client), captures every raw JSON-RPC message
verbatim via an anyio memory-object-stream tap, validates the full v0.6.0
protocol surface (positive flows, server-to-client notifications, dynamic
capability mutations, paginated resources, and stale/invalid cursor -32602
negative controls), and writes sanitized evidence JSON with zero local paths.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import importlib.metadata
import json
import os
import platform
import re
import sys
import uuid
from contextlib import asynccontextmanager
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, AsyncIterator

import anyio
import mcp.types as types
from anyio.streams.memory import MemoryObjectReceiveStream, MemoryObjectSendStream
from mcp.client.session import ClientSession
from mcp.client.stdio import StdioServerParameters, stdio_client
from mcp.shared.exceptions import MCPError
from mcp.shared.message import SessionMessage

EXPECTED_REVISION = "2025-11-25"
EXPECTED_SERVER_NAME = "native-status"
EXPECTED_SERVER_VERSION = "0.7.0"
EXPECTED_SERVER_TITLE = "Synapse Native Status Server"
EXPECTED_WEBSITE_URL = "https://github.com/ptai-eng/synapse-mcp"
EXPECTED_COUNTER_SCOPE = "app.status tool invocations"
EXPECTED_PNG_MAGIC = b"\x89PNG\r\n\x1a\n"
EXPECTED_PNG_SIZE = 68
INVALID_CURSOR_CODE = -32602
INVALID_CURSOR_VALUE = "invalid-cursor"

HOST_ID = "python-mcp-sdk"
LINEAGE_NOTE = (
    "Independent Python MCP SDK implementation (distinct language, transport, "
    "and Pydantic JSON-RPC codec from the TypeScript SDK)"
)

SESSION_TIMEOUT_SECONDS = 20.0
REQUEST_TIMEOUT_SECONDS = 10.0

LEAKED_PATH_PATTERNS = (
    re.compile(
        r"(?:^|[\s\"'=:(])/(?:home|Users|tmp|var/tmp|private/var|private/tmp|mnt/[A-Za-z]|root)/"
    ),
    re.compile(r"[A-Za-z]:\\"),
    re.compile(r"file://", re.IGNORECASE),
)


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def is_strict_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def sanitize_text(text: str) -> str:
    """Redact accidental local filesystem paths from diagnostic messages."""
    redacted = re.sub(
        r"/(?:home|Users|tmp|var/tmp|private/var|private/tmp|mnt/[A-Za-z]|root)/[^\s\"'<>)]*",
        "<redacted-path>",
        text,
    )
    redacted = re.sub(r"[A-Za-z]:\\[^\s\"'<>)]*", "<redacted-path>", redacted)
    redacted = re.sub(r"file://[^\s\"'<>)]*", "<redacted-uri>", redacted, flags=re.IGNORECASE)
    return redacted


def find_leaked_local_paths(value: Any, json_path: str = "$") -> list[str]:
    leaks: list[str] = []
    if isinstance(value, str):
        for pattern in LEAKED_PATH_PATTERNS:
            if pattern.search(value):
                leaks.append(f"{json_path}: matched {pattern.pattern}")
                break
    elif isinstance(value, dict):
        for key, item in value.items():
            if isinstance(key, str):
                for pattern in LEAKED_PATH_PATTERNS:
                    if pattern.search(key):
                        leaks.append(f"{json_path}.<key:{key}>: matched {pattern.pattern}")
                        break
            leaks.extend(find_leaked_local_paths(item, f"{json_path}.{key}"))
    elif isinstance(value, list):
        for idx, item in enumerate(value):
            leaks.extend(find_leaked_local_paths(item, f"{json_path}[{idx}]"))
    return leaks


def dump_wire_message(message: Any) -> dict[str, Any]:
    """Serialize a Python MCP SDK JSONRPCMessage identically to wire JSON."""
    if hasattr(message, "model_dump_json"):
        return json.loads(message.model_dump_json(by_alias=True, exclude_unset=True))
    if isinstance(message, dict):
        return message
    raise TypeError(f"Unsupported wire message type: {type(message)!r}")


def verify_png_data_uri(uri: str, label: str) -> None:
    prefix = "data:image/png;base64,"
    assert isinstance(uri, str) and uri.startswith(prefix), (
        f"{label}: expected PNG data URI starting with {prefix!r}"
    )
    raw = base64.b64decode(uri[len(prefix) :], validate=True)
    assert raw.startswith(EXPECTED_PNG_MAGIC), (
        f"{label}: decoded data URI does not start with PNG magic bytes"
    )


def assert_status_payload(
    payload: Any,
    *,
    expected_ops: int,
    min_uptime_ms: int,
    label: str,
) -> dict[str, Any]:
    assert isinstance(payload, dict), f"{label}: expected JSON object, got {type(payload).__name__}"
    assert payload.get("handled_operations") == expected_ops, (
        f"{label}: expected handled_operations == {expected_ops}, got {payload.get('handled_operations')!r}"
    )
    assert payload.get("counter_scope") == EXPECTED_COUNTER_SCOPE, (
        f"{label}: expected counter_scope == {EXPECTED_COUNTER_SCOPE!r}, "
        f"got {payload.get('counter_scope')!r}"
    )
    uptime = payload.get("uptime_ms")
    assert is_strict_int(uptime) and uptime >= min_uptime_ms, (
        f"{label}: expected integer uptime_ms >= {min_uptime_ms}, got {uptime!r}"
    )
    return payload


@asynccontextmanager
async def tap_stdio_streams(
    raw_read: MemoryObjectReceiveStream[SessionMessage | Exception],
    raw_write: MemoryObjectSendStream[SessionMessage],
    transcript: list[dict[str, Any]],
    session_tag: str,
    negative_control_state: dict[str, str | None],
) -> AsyncIterator[
    tuple[MemoryObjectReceiveStream[SessionMessage | Exception], MemoryObjectSendStream[SessionMessage]]
]:
    """Tee stdio_client streams to capture every raw JSON-RPC message verbatim."""
    client_read_tx, client_read_rx = anyio.create_memory_object_stream[
        SessionMessage | Exception
    ](64)
    client_write_tx, client_write_rx = anyio.create_memory_object_stream[SessionMessage](64)
    writer_flushed = anyio.Event()

    async def forward_server_to_client() -> None:
        try:
            async with client_read_tx:
                async for item in raw_read:
                    entry: dict[str, Any] = {
                        "session": session_tag,
                        "direction": "server",
                    }
                    active_neg = negative_control_state.get("name")
                    if active_neg:
                        entry["negativeControl"] = active_neg
                    if isinstance(item, SessionMessage):
                        entry["message"] = dump_wire_message(item.message)
                    else:
                        entry["transportError"] = sanitize_text(str(item))
                    transcript.append(entry)
                    await client_read_tx.send(item)
        except (anyio.ClosedResourceError, anyio.BrokenResourceError):
            pass

    async def forward_client_to_server() -> None:
        try:
            async with client_write_rx:
                async for item in client_write_rx:
                    entry = {
                        "session": session_tag,
                        "direction": "client",
                        "message": dump_wire_message(item.message),
                    }
                    active_neg = negative_control_state.get("name")
                    if active_neg:
                        entry["negativeControl"] = active_neg
                    transcript.append(entry)
                    await raw_write.send(item)
        except (anyio.ClosedResourceError, anyio.BrokenResourceError):
            pass
        finally:
            writer_flushed.set()

    async with anyio.create_task_group() as tg:
        tg.start_soon(forward_server_to_client)
        tg.start_soon(forward_client_to_server)
        try:
            yield client_read_rx, client_write_tx
        finally:
            await client_write_tx.aclose()
            with anyio.move_on_after(1.0):
                await writer_flushed.wait()
            await client_read_rx.aclose()
            tg.cancel_scope.cancel()


async def run_main_session(
    binary_path: Path,
    transcript: list[dict[str, Any]],
) -> dict[str, Any]:
    """Run the full unpaginated v0.6.0 surface check against native_status."""
    checks: dict[str, Any] = {}
    neg_state: dict[str, str | None] = {"name": None}
    params = StdioServerParameters(command=str(binary_path), args=[])
    log_events: list[types.LoggingMessageNotificationParams] = []
    resource_updates: list[str] = []
    tool_list_changed_count = 0
    resource_list_changed_count = 0

    async def on_log(log_params: types.LoggingMessageNotificationParams) -> None:
        log_events.append(log_params)

    async def on_message(message: types.ServerNotification | Exception) -> None:
        nonlocal tool_list_changed_count, resource_list_changed_count
        if isinstance(message, Exception):
            raise message
        if isinstance(message, types.ResourceUpdatedNotification):
            resource_updates.append(str(message.params.uri))
        elif isinstance(message, types.ToolListChangedNotification):
            tool_list_changed_count += 1
        elif isinstance(message, types.ResourceListChangedNotification):
            resource_list_changed_count += 1

    with anyio.fail_after(SESSION_TIMEOUT_SECONDS):
        async with stdio_client(params, errlog=sys.stderr) as (raw_read, raw_write):
            async with tap_stdio_streams(
                raw_read, raw_write, transcript, "main", neg_state
            ) as (read_stream, write_stream):
                async with ClientSession(
                    read_stream,
                    write_stream,
                    read_timeout_seconds=REQUEST_TIMEOUT_SECONDS,
                    logging_callback=on_log,
                    message_handler=on_message,
                    client_info=types.Implementation(
                        name="synapse-python-interop",
                        version="0.6.0",
                    ),
                    validate_tool_results=True,
                ) as session:
                    # 1. Initialize + notifications/initialized
                    init = await session.initialize()
                    assert init.protocol_version == EXPECTED_REVISION, (
                        f"Expected protocolVersion {EXPECTED_REVISION!r}, got {init.protocol_version!r}"
                    )
                    assert init.server_info.name == EXPECTED_SERVER_NAME, (
                        f"Expected serverInfo.name {EXPECTED_SERVER_NAME!r}, got {init.server_info.name!r}"
                    )
                    assert init.server_info.version == EXPECTED_SERVER_VERSION, (
                        f"Expected serverInfo.version {EXPECTED_SERVER_VERSION!r}, "
                        f"got {init.server_info.version!r}"
                    )
                    assert init.server_info.title == EXPECTED_SERVER_TITLE, (
                        f"Expected serverInfo.title {EXPECTED_SERVER_TITLE!r}, "
                        f"got {init.server_info.title!r}"
                    )
                    assert isinstance(init.server_info.description, str) and init.server_info.description.strip(), (
                        "Expected non-empty serverInfo.description"
                    )
                    assert init.server_info.website_url == EXPECTED_WEBSITE_URL, (
                        f"Expected serverInfo.websiteUrl {EXPECTED_WEBSITE_URL!r}, "
                        f"got {init.server_info.website_url!r}"
                    )
                    assert init.server_info.icons and len(init.server_info.icons) >= 1, (
                        "Expected non-empty serverInfo.icons"
                    )
                    verify_png_data_uri(init.server_info.icons[0].src, "serverInfo.icons[0]")
                    assert isinstance(init.instructions, str) and init.instructions.strip(), (
                        "Expected non-empty initialize.instructions"
                    )
                    assert init.capabilities.tools is not None, "Expected capabilities.tools"
                    assert init.capabilities.tools.list_changed is True, "Expected tools.listChanged == True"
                    assert init.capabilities.resources is not None, "Expected capabilities.resources"
                    assert init.capabilities.resources.list_changed is True, "Expected resources.listChanged == True"
                    assert init.capabilities.resources.subscribe is True, "Expected resources.subscribe == True"
                    assert init.capabilities.prompts is not None, "Expected capabilities.prompts"
                    assert init.capabilities.prompts.list_changed is True, "Expected prompts.listChanged == True"
                    assert init.capabilities.logging is not None, "Expected capabilities.logging"
                    assert init.capabilities.completions is not None, "Expected capabilities.completions"

                    checks["initialize"] = {
                        "protocolVersion": init.protocol_version,
                        "serverInfo": {
                            "name": init.server_info.name,
                            "version": init.server_info.version,
                            "title": init.server_info.title,
                            "websiteUrl": init.server_info.website_url,
                            "iconCount": len(init.server_info.icons),
                        },
                        "hasInstructions": True,
                        "capabilities": ["tools", "resources", "prompts", "logging", "completions"],
                    }

                    # 2. tools/list
                    tools_res = await session.list_tools()
                    status_tool = next((t for t in tools_res.tools if t.name == "app.status"), None)
                    assert status_tool is not None, "tools/list missing app.status"
                    assert isinstance(status_tool.output_schema, dict) and len(status_tool.output_schema) > 0, (
                        "app.status missing outputSchema"
                    )
                    assert (
                        status_tool.annotations is not None
                        and status_tool.annotations.read_only_hint is True
                    ), "app.status missing annotations.readOnlyHint == True"
                    assert status_tool.icons and len(status_tool.icons) >= 1, (
                        "app.status missing icons"
                    )
                    assert isinstance(status_tool.icons[0].src, str) and status_tool.icons[0].src.strip(), (
                        "app.status.icons[0] missing non-empty src"
                    )
                    if status_tool.icons[0].src.startswith("data:image/png;base64,"):
                        verify_png_data_uri(status_tool.icons[0].src, "app.status.icons[0]")

                    # 3. resources/subscribe -> tools/call app.status {} -> notifications/resources/updated -> unsubscribe
                    await session.subscribe_resource("app://status")
                    call_res = await session.call_tool("app.status", {})
                    assert call_res.is_error is not True, "tools/call app.status returned isError=True"
                    structured = assert_status_payload(
                        call_res.structured_content,
                        expected_ops=1,
                        min_uptime_ms=0,
                        label="tools/call structuredContent",
                    )
                    assert call_res.content and len(call_res.content) >= 1, (
                        "tools/call missing fallback text content"
                    )
                    first_block = call_res.content[0]
                    assert isinstance(first_block, types.TextContent), (
                        f"Expected TextContent fallback block, got {type(first_block).__name__}"
                    )
                    fallback_json = json.loads(first_block.text)
                    assert fallback_json == structured, (
                        f"tools/call fallback text JSON {fallback_json!r} != structuredContent {structured!r}"
                    )
                    assert resource_updates == ["app://status"], (
                        f"Expected ['app://status'] update notification, got {resource_updates!r}"
                    )
                    await session.unsubscribe_resource("app://status")
                    after_unsub = await session.call_tool(
                        "app.mutate_demo", {"action": "notify_status"}
                    )
                    assert after_unsub.structured_content == {
                        "action": "notify_status",
                        "applied": False,
                    }, f"Expected notify_status after unsubscribe to be unapplied, got {after_unsub.structured_content!r}"
                    assert resource_updates == ["app://status"], (
                        "Received resource update after unsubscribe"
                    )

                    # 3b. logging/setLevel + notifications/progress + notifications/message threshold
                    await session.set_logging_level("warning")
                    progress_events: list[tuple[float, float | None, str | None]] = []

                    async def on_progress(
                        progress: float, total: float | None, message: str | None
                    ) -> None:
                        progress_events.append((progress, total, message))

                    progress_res = await session.call_tool(
                        "app.progress_demo",
                        {"steps": 3, "logger": "python-interop"},
                        progress_callback=on_progress,
                    )
                    assert progress_res.structured_content == {
                        "steps": 3,
                        "progress_emitted": 3,
                        "logs_emitted": 1,
                    }, f"Unexpected app.progress_demo output: {progress_res.structured_content!r}"
                    assert len(progress_events) == 3, (
                        f"Expected 3 progress notifications, got {progress_events!r}"
                    )
                    assert [e[0] for e in progress_events] == [1.0, 2.0, 3.0]
                    assert [e[1] for e in progress_events] == [3.0, 3.0, 3.0]
                    assert progress_events[2][2] == "step 3/3"
                    assert len(log_events) == 1, (
                        f"Expected exactly 1 warning log notification, got {log_events!r}"
                    )
                    assert log_events[0].level == "warning"
                    assert log_events[0].logger == "python-interop"
                    assert log_events[0].data == {"event": "progress_demo_warning", "steps": 3}

                    # 3c. Dynamic tool mutation + notifications/tools/list_changed
                    add_tool_res = await session.call_tool(
                        "app.mutate_demo", {"action": "add_tool"}
                    )
                    assert add_tool_res.structured_content == {
                        "action": "add_tool",
                        "applied": True,
                    }
                    assert tool_list_changed_count == 1
                    tools_after_add = await session.list_tools()
                    assert any(t.name == "app.dynamic_ping" for t in tools_after_add.tools)
                    dyn_ping_res = await session.call_tool("app.dynamic_ping", {})
                    assert dyn_ping_res.structured_content == {"dynamic": True, "ok": True}
                    rem_tool_res = await session.call_tool(
                        "app.mutate_demo", {"action": "remove_tool"}
                    )
                    assert rem_tool_res.structured_content == {
                        "action": "remove_tool",
                        "applied": True,
                    }
                    assert tool_list_changed_count == 2
                    tools_after_rem = await session.list_tools()
                    assert not any(t.name == "app.dynamic_ping" for t in tools_after_rem.tools)

                    checks["notifications"] = {
                        "progressCount": len(progress_events),
                        "logWarningCount": len(log_events),
                        "resourceUpdateUris": list(resource_updates),
                        "toolListChangedCount": tool_list_changed_count,
                        "resourceListChangedCount": resource_list_changed_count,
                    }

                    checks["tools"] = {
                        "toolName": status_tool.name,
                        "hasOutputSchema": True,
                        "readOnlyHint": True,
                        "iconCount": len(status_tool.icons),
                        "handledOperations": structured["handled_operations"],
                        "counterScope": structured["counter_scope"],
                        "fallbackMatchesStructured": True,
                    }

                    # 4. resources/list (unpaginated)
                    resources_res = await session.list_resources()
                    by_uri = {r.uri: r for r in resources_res.resources}
                    assert "app://status" in by_uri, "resources/list missing app://status"
                    assert "app://badge.png" in by_uri, "resources/list missing app://badge.png"
                    assert by_uri["app://status"].mime_type == "application/json", (
                        f"app://status unexpected mimeType: {by_uri['app://status'].mime_type!r}"
                    )
                    assert by_uri["app://badge.png"].mime_type == "image/png", (
                        f"app://badge.png unexpected mimeType: {by_uri['app://badge.png'].mime_type!r}"
                    )
                    assert by_uri["app://badge.png"].size == EXPECTED_PNG_SIZE, (
                        f"app://badge.png expected size {EXPECTED_PNG_SIZE}, "
                        f"got {by_uri['app://badge.png'].size!r}"
                    )

                    # 5. resources/templates/list
                    templates_res = await session.list_resource_templates()
                    metrics_tpl = next(
                        (
                            tpl
                            for tpl in templates_res.resource_templates
                            if tpl.uri_template == "app://metrics/{section}"
                        ),
                        None,
                    )
                    assert metrics_tpl is not None, (
                        "resources/templates/list missing app://metrics/{section}"
                    )
                    assert metrics_tpl.mime_type == "application/json", (
                        f"app://metrics/{{section}} unexpected mimeType: {metrics_tpl.mime_type!r}"
                    )

                    # 6. resources/read: app://status, app://badge.png, app://metrics/runtime
                    status_read = await session.read_resource("app://status")
                    assert len(status_read.contents) == 1, "resources/read app://status expected 1 content"
                    status_content = status_read.contents[0]
                    assert isinstance(status_content, types.TextResourceContents), (
                        "app://status expected TextResourceContents"
                    )
                    assert status_content.mime_type == "application/json", (
                        f"app://status read mimeType mismatch: {status_content.mime_type!r}"
                    )
                    status_snapshot = assert_status_payload(
                        json.loads(status_content.text),
                        expected_ops=structured["handled_operations"],
                        min_uptime_ms=structured["uptime_ms"],
                        label="resources/read app://status",
                    )

                    badge_read = await session.read_resource("app://badge.png")
                    assert len(badge_read.contents) == 1, "resources/read app://badge.png expected 1 content"
                    badge_content = badge_read.contents[0]
                    assert isinstance(badge_content, types.BlobResourceContents), (
                        "app://badge.png expected BlobResourceContents"
                    )
                    assert badge_content.mime_type == "image/png", (
                        f"app://badge.png read mimeType mismatch: {badge_content.mime_type!r}"
                    )
                    badge_bytes = base64.b64decode(badge_content.blob, validate=True)
                    assert len(badge_bytes) == EXPECTED_PNG_SIZE, (
                        f"app://badge.png expected {EXPECTED_PNG_SIZE} bytes, got {len(badge_bytes)}"
                    )
                    assert badge_bytes.startswith(EXPECTED_PNG_MAGIC), (
                        "app://badge.png decoded bytes do not start with PNG magic header"
                    )

                    metrics_read = await session.read_resource("app://metrics/runtime")
                    assert len(metrics_read.contents) == 1, (
                        "resources/read app://metrics/runtime expected 1 content"
                    )
                    metrics_content = metrics_read.contents[0]
                    assert isinstance(metrics_content, types.TextResourceContents), (
                        "app://metrics/runtime expected TextResourceContents"
                    )
                    assert metrics_content.mime_type == "application/json", (
                        f"app://metrics/runtime read mimeType mismatch: {metrics_content.mime_type!r}"
                    )
                    metrics_payload = json.loads(metrics_content.text)
                    assert isinstance(metrics_payload, dict), "app://metrics/runtime expected JSON object"
                    assert metrics_payload.get("section") == "runtime", (
                        f"app://metrics/runtime expected section=='runtime', got {metrics_payload.get('section')!r}"
                    )
                    assert (
                        is_strict_int(metrics_payload.get("uptime_ms"))
                        and metrics_payload["uptime_ms"] >= 0
                    ), f"app://metrics/runtime invalid uptime_ms: {metrics_payload.get('uptime_ms')!r}"

                    checks["resources"] = {
                        "staticUris": sorted(by_uri.keys()),
                        "templateUris": [t.uri_template for t in templates_res.resource_templates],
                        "badgeByteLength": len(badge_bytes),
                        "badgePngMagicVerified": True,
                        "metricsSection": metrics_payload["section"],
                    }

                    # 7. prompts/list
                    prompts_res = await session.list_prompts()
                    explain_prompt = next(
                        (p for p in prompts_res.prompts if p.name == "explain_status"), None
                    )
                    assert explain_prompt is not None, "prompts/list missing explain_status"
                    assert isinstance(explain_prompt.title, str) and explain_prompt.title.strip(), (
                        "explain_status missing non-empty title"
                    )
                    arg_names = [a.name for a in (explain_prompt.arguments or [])]
                    assert "style" in arg_names, f"explain_status missing 'style' argument: {arg_names!r}"

                    # 8. prompts/get explain_status {} AND {"style": "detailed"}
                    prompt_default = await session.get_prompt("explain_status", {})
                    assert len(prompt_default.messages) >= 1, "prompts/get default returned no messages"
                    default_msg0 = prompt_default.messages[0]
                    assert default_msg0.role == "user", (
                        f"prompts/get default role expected 'user', got {default_msg0.role!r}"
                    )
                    assert isinstance(default_msg0.content, types.TextContent), (
                        "prompts/get default message[0] expected TextContent"
                    )
                    prompt_prefix = "Explain this application status: "
                    assert default_msg0.content.text.startswith(prompt_prefix), (
                        f"prompts/get default text missing expected prefix {prompt_prefix!r}"
                    )
                    assert_status_payload(
                        json.loads(default_msg0.content.text[len(prompt_prefix) :]),
                        expected_ops=structured["handled_operations"],
                        min_uptime_ms=status_snapshot["uptime_ms"],
                        label="prompts/get explain_status {}",
                    )

                    prompt_detailed = await session.get_prompt(
                        "explain_status", {"style": "detailed"}
                    )
                    assert len(prompt_detailed.messages) == 2, (
                        f"prompts/get detailed expected 2 messages, got {len(prompt_detailed.messages)}"
                    )
                    embedded_msg = prompt_detailed.messages[1]
                    assert isinstance(embedded_msg.content, types.EmbeddedResource), (
                        f"prompts/get detailed message[1] expected EmbeddedResource, "
                        f"got {type(embedded_msg.content).__name__}"
                    )
                    assert embedded_msg.content.type == "resource", (
                        f"Expected embedded block type=='resource', got {embedded_msg.content.type!r}"
                    )
                    assert embedded_msg.content.resource.uri, (
                        "Embedded resource missing uri"
                    )

                    checks["prompts"] = {
                        "promptName": explain_prompt.name,
                        "title": explain_prompt.title,
                        "arguments": arg_names,
                        "defaultMessageCount": len(prompt_default.messages),
                        "detailedMessageCount": len(prompt_detailed.messages),
                        "detailedEmbeddedResourceUri": str(embedded_msg.content.resource.uri),
                    }

                    # 9. completion/complete (ref/resource + ref/prompt with context)
                    comp_resource = await session.complete(
                        ref=types.ResourceTemplateReference(
                            type="ref/resource", uri="app://metrics/{section}"
                        ),
                        argument={"name": "section", "value": "r"},
                    )
                    assert comp_resource.completion.values == ["runtime"], (
                        f"completion/complete ref/resource expected ['runtime'], "
                        f"got {comp_resource.completion.values!r}"
                    )

                    comp_prompt = await session.complete(
                        ref=types.PromptReference(type="ref/prompt", name="explain_status"),
                        argument={"name": "style", "value": ""},
                        context_arguments={"section": "runtime"},
                    )
                    assert comp_prompt.completion.values == ["brief", "detailed"], (
                        f"completion/complete ref/prompt expected ['brief', 'detailed'], "
                        f"got {comp_prompt.completion.values!r}"
                    )

                    checks["completions"] = {
                        "resourceValues": list(comp_resource.completion.values),
                        "promptValues": list(comp_prompt.completion.values),
                    }

    return checks


async def run_paginated_session(
    binary_path: Path,
    transcript: list[dict[str, Any]],
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Run paginated resources/list (--page-size=1) + stale/invalid cursor -32602 controls."""
    neg_state: dict[str, str | None] = {"name": None}
    params = StdioServerParameters(command=str(binary_path), args=["--page-size=1"])
    paged_res_list_changed = 0

    async def on_paged_message(message: types.ServerNotification | Exception) -> None:
        nonlocal paged_res_list_changed
        if isinstance(message, Exception):
            raise message
        if isinstance(message, types.ResourceListChangedNotification):
            paged_res_list_changed += 1

    with anyio.fail_after(SESSION_TIMEOUT_SECONDS):
        async with stdio_client(params, errlog=sys.stderr) as (raw_read, raw_write):
            async with tap_stdio_streams(
                raw_read, raw_write, transcript, "paginated", neg_state
            ) as (read_stream, write_stream):
                async with ClientSession(
                    read_stream,
                    write_stream,
                    read_timeout_seconds=REQUEST_TIMEOUT_SECONDS,
                    message_handler=on_paged_message,
                    client_info=types.Implementation(
                        name="synapse-python-interop",
                        version="0.6.0",
                    ),
                    validate_tool_results=True,
                ) as session:
                    init = await session.initialize()
                    assert init.protocol_version == EXPECTED_REVISION, (
                        f"Paginated session expected protocolVersion {EXPECTED_REVISION!r}, "
                        f"got {init.protocol_version!r}"
                    )

                    page1 = await session.list_resources()
                    assert len(page1.resources) == 1, (
                        f"Paginated page 1 expected 1 resource, got {len(page1.resources)}"
                    )
                    assert isinstance(page1.next_cursor, str) and len(page1.next_cursor) == 32, (
                        f"Paginated page 1 expected 32-char nextCursor, got {page1.next_cursor!r}"
                    )

                    page2 = await session.list_resources(
                        params=types.PaginatedRequestParams(cursor=page1.next_cursor)
                    )
                    assert len(page2.resources) == 1, (
                        f"Paginated page 2 expected 1 resource, got {len(page2.resources)}"
                    )
                    assert page2.next_cursor is None, (
                        f"Paginated page 2 expected nextCursor is None, got {page2.next_cursor!r}"
                    )

                    combined_uris = [page1.resources[0].uri, page2.resources[0].uri]
                    assert combined_uris == ["app://badge.png", "app://status"], (
                        f"Paginated URIs expected ['app://badge.png', 'app://status'], got {combined_uris!r}"
                    )

                    # Dynamic mutation invalidates prior generation cursor with -32602
                    add_res = await session.call_tool("app.mutate_demo", {"action": "add_resource"})
                    assert add_res.structured_content == {
                        "action": "add_resource",
                        "applied": True,
                    }
                    assert paged_res_list_changed == 1

                    neg_state["name"] = "stale-cursor"
                    stale_error: MCPError | None = None
                    try:
                        await session.list_resources(
                            params=types.PaginatedRequestParams(cursor=page1.next_cursor)
                        )
                    except MCPError as exc:
                        stale_error = exc
                    finally:
                        neg_state["name"] = None

                    assert stale_error is not None, (
                        "Negative control failed: stale cursor after mutation unexpectedly succeeded"
                    )
                    assert stale_error.code == INVALID_CURSOR_CODE, (
                        f"Stale cursor expected JSON-RPC error code {INVALID_CURSOR_CODE}, "
                        f"got {stale_error.code}"
                    )
                    stale_exchange = [
                        entry
                        for entry in transcript
                        if entry.get("session") == "paginated"
                        and entry.get("negativeControl") == "stale-cursor"
                    ]
                    assert len(stale_exchange) >= 2

                    rem_res = await session.call_tool("app.mutate_demo", {"action": "remove_resource"})
                    assert rem_res.structured_content == {
                        "action": "remove_resource",
                        "applied": True,
                    }
                    assert paged_res_list_changed == 2

                    pagination_summary = {
                        "pageSize": 1,
                        "page1Uris": [page1.resources[0].uri],
                        "page1NextCursorLength": len(page1.next_cursor),
                        "page2Uris": [page2.resources[0].uri],
                        "page2NextCursor": page2.next_cursor,
                        "combinedUris": combined_uris,
                        "resourceListChangedCount": paged_res_list_changed,
                    }

                    # Negative control: invalid cursor MUST fail with JSON-RPC -32602
                    neg_state["name"] = "invalid-cursor"
                    caught_error: MCPError | None = None
                    try:
                        await session.list_resources(
                            params=types.PaginatedRequestParams(cursor=INVALID_CURSOR_VALUE)
                        )
                    except MCPError as exc:
                        caught_error = exc
                    finally:
                        neg_state["name"] = None

                    assert caught_error is not None, (
                        "Negative control failed: invalid cursor unexpectedly succeeded"
                    )
                    assert caught_error.code == INVALID_CURSOR_CODE, (
                        f"Negative control expected JSON-RPC error code {INVALID_CURSOR_CODE}, "
                        f"got {caught_error.code}"
                    )

                    neg_exchange = [
                        entry
                        for entry in transcript
                        if entry.get("session") == "paginated"
                        and entry.get("negativeControl") == "invalid-cursor"
                    ]
                    assert len(neg_exchange) >= 2, (
                        "Negative control wire exchange missing client request or server error response"
                    )

                    negative_controls = {
                        "invalidCursorErrorCode": caught_error.code,
                        "invalidCursorMessage": sanitize_text(caught_error.message),
                        "invalidCursorExchange": neg_exchange,
                        "staleCursorErrorCode": stale_error.code,
                        "staleCursorMessage": sanitize_text(stale_error.message),
                        "staleCursorExchange": stale_exchange,
                    }

    return pagination_summary, negative_controls


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Run official Python MCP SDK interop verification against native_status."
    )
    parser.add_argument("--binary", required=True, help="Path to native_status executable")
    parser.add_argument("--output", required=True, help="Destination JSON evidence file path")
    parser.add_argument("--compiler", default="unknown", help="Compiler identifier string")
    parser.add_argument("--stdlib", default="unknown", help="C++ standard library identifier string")
    parser.add_argument("--source-commit", default="unknown", help="Git commit SHA of server build")
    return parser.parse_args(argv)


async def run_all(args: argparse.Namespace) -> int:
    started_at = utc_now_iso()
    transcript: list[dict[str, Any]] = []
    binary_path = Path(args.binary).resolve()
    output_path = Path(args.output).resolve()

    mcp_sdk_version = importlib.metadata.version("mcp")
    evidence_doc: dict[str, Any] = {
        "schemaVersion": "1.0",
        "runId": str(uuid.uuid4()),
        "status": "running",
        "startedAt": started_at,
        "finishedAt": None,
        "host": HOST_ID,
        "lineageNote": LINEAGE_NOTE,
        "evidence": {
            "host": HOST_ID,
            "server": binary_path.name,
            "binarySHA256": None,
            "pythonVersion": platform.python_version(),
            "mcpSdkVersion": mcp_sdk_version,
            "os": f"{platform.system().lower()} {platform.machine()} {platform.release()}",
            "compiler": args.compiler,
            "standardLibrary": args.stdlib,
            "sourceCommit": args.source_commit,
            "negotiatedRevision": None,
        },
        "checks": {},
        "negativeControls": {},
        "transcript": transcript,
    }

    exit_code = 0
    try:
        assert binary_path.is_file(), "Server binary does not exist"
        assert os.access(binary_path, os.X_OK), "Server binary is not executable"
        evidence_doc["evidence"]["binarySHA256"] = sha256_file(binary_path)

        main_checks = await run_main_session(binary_path, transcript)
        pagination_checks, negative_controls = await run_paginated_session(binary_path, transcript)

        # Verify wire-level notifications/initialized in both sessions
        for session_name in ("main", "paginated"):
            init_req_idx = next(
                (
                    idx
                    for idx, e in enumerate(transcript)
                    if e.get("session") == session_name
                    and e.get("direction") == "client"
                    and e.get("message", {}).get("method") == "initialize"
                ),
                None,
            )
            assert init_req_idx is not None, f"Session {session_name!r} missing wire initialize request"
            init_req = transcript[init_req_idx]["message"]
            assert init_req.get("params", {}).get("protocolVersion") == EXPECTED_REVISION, (
                f"Session {session_name!r} client initialize protocolVersion != {EXPECTED_REVISION!r}"
            )
            init_resp_idx = next(
                (
                    idx
                    for idx, e in enumerate(transcript)
                    if idx > init_req_idx
                    and e.get("session") == session_name
                    and e.get("direction") == "server"
                    and e.get("message", {}).get("id") == init_req.get("id")
                ),
                None,
            )
            assert init_resp_idx is not None, f"Session {session_name!r} missing wire initialize response"
            initialized_idx = next(
                (
                    idx
                    for idx, e in enumerate(transcript)
                    if idx > init_resp_idx
                    and e.get("session") == session_name
                    and e.get("direction") == "client"
                    and e.get("message", {}).get("method") == "notifications/initialized"
                ),
                None,
            )
            assert initialized_idx is not None, (
                f"Session {session_name!r} missing wire notifications/initialized"
            )

        evidence_doc["checks"] = {
            **main_checks,
            "pagination": pagination_checks,
        }
        evidence_doc["negativeControls"] = negative_controls
        evidence_doc["evidence"]["negotiatedRevision"] = EXPECTED_REVISION
        evidence_doc["status"] = "passed"
    except BaseException as exc:
        if isinstance(exc, KeyboardInterrupt):
            raise
        evidence_doc["status"] = "failed"
        evidence_doc["error"] = sanitize_text(f"{type(exc).__name__}: {exc}")
        print(f"Python MCP interop failure: {evidence_doc['error']}", file=sys.stderr)
        exit_code = 1
    finally:
        evidence_doc["finishedAt"] = utc_now_iso()
        leaks = find_leaked_local_paths(evidence_doc)
        if leaks:
            evidence_doc["status"] = "failed"
            evidence_doc["error"] = f"Privacy guard rejected leaked local paths: {leaks[:5]}"
            print(evidence_doc["error"], file=sys.stderr)
            exit_code = 1
        else:
            output_path.parent.mkdir(parents=True, exist_ok=True)
            output_path.write_text(
                json.dumps(evidence_doc, indent=2, ensure_ascii=False) + "\n",
                encoding="utf-8",
            )

    if exit_code == 0:
        print(
            json.dumps(
                {
                    "status": evidence_doc["status"],
                    "host": HOST_ID,
                    "mcpSdkVersion": mcp_sdk_version,
                    "negotiatedRevision": evidence_doc["evidence"]["negotiatedRevision"],
                    "transcriptEntries": len(transcript),
                    "invalidCursorErrorCode": evidence_doc["negativeControls"][
                        "invalidCursorErrorCode"
                    ],
                },
                indent=2,
            )
        )
    return exit_code


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    return anyio.run(run_all, args)


if __name__ == "__main__":
    raise SystemExit(main())

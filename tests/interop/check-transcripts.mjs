#!/usr/bin/env node
// Strict transcript and evidence validator for Synapse MCP v0.6.0 multi-host interop.
// Supports --check-python <path>, --check-inspector <path>, and --self-test.

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';

const EXPECTED_REVISION = '2025-11-25';
const EXPECTED_SERVER_NAME = 'native-status';
const EXPECTED_SERVER_VERSION = '0.6.0';
const EXPECTED_INSPECTOR_VERSION = '2.12.0';
const EXPECTED_COUNTER_SCOPE = 'app.status tool invocations';
const EXPECTED_PNG_SIZE = 68;
const EXPECTED_PNG_MAGIC = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
const INVALID_CURSOR_CODE = -32602;
const INVALID_CURSOR_VALUE = 'invalid-cursor';

const LEAKED_PATH_PATTERNS = [
  /(?:^|[\s"'=:(])\/(?:home|Users|tmp|var\/tmp|private\/var|private\/tmp|mnt\/[A-Za-z]|root)\//,
  /[A-Za-z]:\\/,
  /file:\/\//i,
];

function fail(message) {
  throw new Error(message);
}

function check(condition, message) {
  if (!condition) fail(message);
}

function findLeakedLocalPaths(value, path = '$') {
  const leaks = [];
  if (typeof value === 'string') {
    for (const pattern of LEAKED_PATH_PATTERNS) {
      if (pattern.test(value)) {
        leaks.push(`${path}: matched ${pattern}`);
        break;
      }
    }
  } else if (Array.isArray(value)) {
    for (let i = 0; i < value.length; ++i) {
      leaks.push(...findLeakedLocalPaths(value[i], `${path}[${i}]`));
    }
  } else if (value && typeof value === 'object') {
    for (const [key, item] of Object.entries(value)) {
      for (const pattern of LEAKED_PATH_PATTERNS) {
        if (pattern.test(key)) {
          leaks.push(`${path}.<key:${key}>: matched ${pattern}`);
          break;
        }
      }
      leaks.push(...findLeakedLocalPaths(item, `${path}.${key}`));
    }
  }
  return leaks;
}

function entryScope(entry) {
  if (entry.session !== undefined) return `session:${entry.session}`;
  if (entry.invocationIndex !== undefined) return `invocation:${entry.invocationIndex}`;
  return 'default';
}

function pairExchanges(transcript) {
  check(Array.isArray(transcript) && transcript.length > 0, 'transcript must be a non-empty array');
  const pending = new Map();
  const exchanges = [];
  const notifications = [];
  const serverNotifications = [];
  const unmatchedErrors = [];

  for (let i = 0; i < transcript.length; ++i) {
    const entry = transcript[i];
    check(entry && typeof entry === 'object', `transcript[${i}] must be an object`);
    check(
      entry.direction === 'client' || entry.direction === 'server',
      `transcript[${i}].direction must be 'client' or 'server'`,
    );
    const msg = entry.message;
    check(msg && typeof msg === 'object', `transcript[${i}].message must be an object`);
    check(msg.jsonrpc === '2.0', `transcript[${i}].message.jsonrpc must be '2.0'`);
    const scope = entryScope(entry);

    if (entry.direction === 'client' && typeof msg.method === 'string') {
      if (msg.id !== undefined) {
        const key = `${scope}::${String(msg.id)}`;
        pending.set(key, {
          scope,
          requestIndex: i,
          requestEntry: entry,
          request: msg,
        });
      } else {
        notifications.push({ scope, index: i, entry, message: msg });
      }
    } else if (entry.direction === 'server' && msg.id === undefined && typeof msg.method === 'string') {
      serverNotifications.push({ scope, index: i, entry, message: msg });
    } else if (entry.direction === 'server' && msg.id !== undefined) {
      const key = `${scope}::${String(msg.id)}`;
      const req = pending.get(key);
      if (req) {
        pending.delete(key);
        exchanges.push({
          ...req,
          responseIndex: i,
          responseEntry: entry,
          response: msg,
        });
      } else if (msg.error !== undefined) {
        unmatchedErrors.push({ index: i, entry, message: msg });
      }
    } else if (msg.error !== undefined) {
      unmatchedErrors.push({ index: i, entry, message: msg });
    }
  }

  return { exchanges, notifications, serverNotifications, unmatchedErrors };
}

function validatePngDataUri(uri, label) {
  const prefix = 'data:image/png;base64,';
  check(typeof uri === 'string' && uri.startsWith(prefix), `${label}: expected PNG data URI`);
  const raw = Buffer.from(uri.slice(prefix.length), 'base64');
  check(
    raw.length >= EXPECTED_PNG_MAGIC.length &&
      raw.subarray(0, EXPECTED_PNG_MAGIC.length).equals(EXPECTED_PNG_MAGIC),
    `${label}: icon does not decode to PNG magic bytes`,
  );
}

function validatePngBlob(blob, label) {
  check(typeof blob === 'string' && blob.length > 0, `${label}: missing base64 blob`);
  check(/^[A-Za-z0-9+/]+={0,2}$/.test(blob) && blob.length % 4 === 0, `${label}: invalid base64 encoding`);
  const decoded = Buffer.from(blob, 'base64');
  check(
    decoded.length === EXPECTED_PNG_SIZE,
    `${label}: expected ${EXPECTED_PNG_SIZE} decoded PNG bytes, got ${decoded.length}`,
  );
  check(
    decoded.subarray(0, EXPECTED_PNG_MAGIC.length).equals(EXPECTED_PNG_MAGIC),
    `${label}: decoded blob missing PNG magic header`,
  );
}

function validateStatusJson(obj, { exactHandledOps, label }) {
  check(obj && typeof obj === 'object' && !Array.isArray(obj), `${label}: status payload must be an object`);
  check(
    obj.counter_scope === EXPECTED_COUNTER_SCOPE,
    `${label}: counter_scope must be ${JSON.stringify(EXPECTED_COUNTER_SCOPE)}`,
  );
  check(
    Number.isInteger(obj.uptime_ms) && obj.uptime_ms >= 0,
    `${label}: uptime_ms must be a non-negative integer`,
  );
  check(
    Number.isInteger(obj.handled_operations) && obj.handled_operations >= 0,
    `${label}: handled_operations must be a non-negative integer`,
  );
  if (exactHandledOps !== undefined) {
    check(
      obj.handled_operations === exactHandledOps,
      `${label}: expected handled_operations === ${exactHandledOps}, got ${obj.handled_operations}`,
    );
  }
}

function validateInitializeExchange(ex, notifications, scopeLabel, { requireInspectorClient = false } = {}) {
  check(ex, `${scopeLabel}: missing wire initialize exchange`);
  check(!ex.response.error, `${scopeLabel}: initialize returned JSON-RPC error`);
  check(
    ex.request.params?.protocolVersion === EXPECTED_REVISION,
    `${scopeLabel}: client initialize protocolVersion must be ${EXPECTED_REVISION}`,
  );
  if (requireInspectorClient) {
    check(
      /inspector/i.test(String(ex.request.params?.clientInfo?.name ?? '')),
      `${scopeLabel}: clientInfo.name must identify MCP Inspector`,
    );
  }
  const result = ex.response.result;
  check(result && typeof result === 'object', `${scopeLabel}: initialize missing result`);
  check(
    result.protocolVersion === EXPECTED_REVISION,
    `${scopeLabel}: server initialize protocolVersion must be ${EXPECTED_REVISION}, got ${result.protocolVersion}`,
  );
  check(
    result.serverInfo?.name === EXPECTED_SERVER_NAME,
    `${scopeLabel}: serverInfo.name must be ${EXPECTED_SERVER_NAME}`,
  );
  check(
    result.serverInfo?.version === EXPECTED_SERVER_VERSION,
    `${scopeLabel}: serverInfo.version must be ${EXPECTED_SERVER_VERSION}, got ${result.serverInfo?.version}`,
  );
  check(
    typeof result.serverInfo?.title === 'string' && result.serverInfo.title.trim().length > 0,
    `${scopeLabel}: serverInfo.title must be non-empty`,
  );
  check(
    Array.isArray(result.serverInfo?.icons) && result.serverInfo.icons.length >= 1,
    `${scopeLabel}: serverInfo.icons must be non-empty`,
  );
  validatePngDataUri(result.serverInfo.icons[0].src, `${scopeLabel}.serverInfo.icons[0]`);
  check(
    typeof result.instructions === 'string' && result.instructions.trim().length > 0,
    `${scopeLabel}: initialize.instructions must be non-empty`,
  );
  for (const cap of ['tools', 'resources', 'prompts', 'completions', 'logging']) {
    check(
      result.capabilities?.[cap] && typeof result.capabilities[cap] === 'object',
      `${scopeLabel}: initialize missing capabilities.${cap}`,
    );
  }
  check(
    result.capabilities.tools.listChanged === true,
    `${scopeLabel}: capabilities.tools.listChanged must be true`,
  );
  check(
    result.capabilities.resources.listChanged === true,
    `${scopeLabel}: capabilities.resources.listChanged must be true`,
  );
  check(
    result.capabilities.resources.subscribe === true,
    `${scopeLabel}: capabilities.resources.subscribe must be true`,
  );
  check(
    result.capabilities.prompts.listChanged === true,
    `${scopeLabel}: capabilities.prompts.listChanged must be true`,
  );

  const initializedNotif = notifications.find(
    (n) =>
      n.scope === ex.scope &&
      n.index > ex.responseIndex &&
      n.message.method === 'notifications/initialized',
  );
  check(
    Boolean(initializedNotif),
    `${scopeLabel}: missing notifications/initialized after initialize response`,
  );
}

function validateCommonEnvelope(doc, expectedHost) {
  check(doc && typeof doc === 'object' && !Array.isArray(doc), 'Evidence document must be a JSON object');
  const leaks = findLeakedLocalPaths(doc);
  check(leaks.length === 0, `Leaked local filesystem paths detected: ${leaks.slice(0, 5).join('; ')}`);

  check(doc.status === 'passed', `Evidence status must be 'passed', got ${JSON.stringify(doc.status)}`);
  check(typeof doc.runId === 'string' && doc.runId.length > 0, 'Missing runId');
  check(typeof doc.startedAt === 'string' && doc.startedAt.length > 0, 'Missing startedAt');
  check(typeof doc.finishedAt === 'string' && doc.finishedAt.length > 0, 'Missing finishedAt');
  check(doc.host === expectedHost, `Expected host ${expectedHost}, got ${JSON.stringify(doc.host)}`);
  check(typeof doc.lineageNote === 'string' && doc.lineageNote.trim().length > 0, 'Missing lineageNote');

  const ev = doc.evidence;
  check(ev && typeof ev === 'object', 'Missing evidence metadata object');
  check(
    typeof ev.server === 'string' && /^native_status(?:\.exe)?$/.test(ev.server),
    `evidence.server must be basename 'native_status', got ${ev.server}`,
  );
  check(
    typeof ev.binarySHA256 === 'string' && /^[a-f0-9]{64}$/.test(ev.binarySHA256),
    'evidence.binarySHA256 must be a 64-char lowercase hex SHA-256',
  );
  check(
    ev.negotiatedRevision === EXPECTED_REVISION,
    `evidence.negotiatedRevision must be ${EXPECTED_REVISION}, got ${ev.negotiatedRevision}`,
  );
  for (const field of ['os', 'compiler', 'standardLibrary', 'sourceCommit']) {
    check(typeof ev[field] === 'string' && ev[field].trim().length > 0, `Missing evidence.${field}`);
  }
}

function validateCommonCoreWireSurface(exchanges, { requireExactOpsOnReads }) {
  // tools/list
  const toolsList = exchanges.find((ex) => ex.request.method === 'tools/list' && !ex.response.error);
  check(toolsList, 'Missing wire tools/list exchange');
  const statusTool = toolsList.response.result?.tools?.find((t) => t.name === 'app.status');
  check(statusTool, 'tools/list missing app.status');
  check(
    statusTool.outputSchema && typeof statusTool.outputSchema === 'object',
    'tools/list app.status missing outputSchema',
  );
  check(
    statusTool.annotations?.readOnlyHint === true,
    'tools/list app.status missing annotations.readOnlyHint === true',
  );
  check(
    Array.isArray(statusTool.icons) && statusTool.icons.length >= 1,
    'tools/list app.status missing icons',
  );
  check(
    typeof statusTool.icons[0]?.src === 'string' && statusTool.icons[0].src.trim().length > 0,
    'tools/list app.status.icons[0] missing non-empty src',
  );
  if (statusTool.icons[0].src.startsWith('data:image/png;base64,')) {
    validatePngDataUri(statusTool.icons[0].src, 'tools/list app.status.icons[0]');
  }

  // tools/call app.status
  const toolCall = exchanges.find(
    (ex) =>
      ex.request.method === 'tools/call' &&
      ex.request.params?.name === 'app.status' &&
      !ex.response.error,
  );
  check(toolCall, 'Missing wire tools/call app.status exchange');
  const callResult = toolCall.response.result;
  check(callResult && typeof callResult === 'object', 'tools/call missing result');
  check(callResult.isError !== true, 'tools/call app.status returned isError === true');
  check(
    callResult.structuredContent && typeof callResult.structuredContent === 'object',
    'tools/call app.status missing structuredContent',
  );
  validateStatusJson(callResult.structuredContent, {
    exactHandledOps: 1,
    label: 'tools/call structuredContent',
  });
  const textBlock = callResult.content?.find((c) => c.type === 'text');
  check(textBlock && typeof textBlock.text === 'string', 'tools/call app.status missing fallback text content');
  let fallbackParsed;
  try {
    fallbackParsed = JSON.parse(textBlock.text);
  } catch {
    fail('tools/call app.status fallback text is not valid JSON');
  }
  assert.deepEqual(
    fallbackParsed,
    callResult.structuredContent,
    'tools/call fallback text JSON must match structuredContent',
  );

  // resources/list (unpaginated: both app://status and app://badge.png present)
  const unpaginatedResources = exchanges.find(
    (ex) =>
      ex.request.method === 'resources/list' &&
      !ex.response.error &&
      Array.isArray(ex.response.result?.resources) &&
      ex.response.result.resources.some((r) => r.uri === 'app://status') &&
      ex.response.result.resources.some((r) => r.uri === 'app://badge.png'),
  );
  check(unpaginatedResources, 'Missing unpaginated resources/list containing app://status and app://badge.png');
  const badgeEntry = unpaginatedResources.response.result.resources.find((r) => r.uri === 'app://badge.png');
  check(badgeEntry.size === EXPECTED_PNG_SIZE, `resources/list app://badge.png size must be ${EXPECTED_PNG_SIZE}`);
  check(badgeEntry.mimeType === 'image/png', 'resources/list app://badge.png mimeType must be image/png');

  // resources/templates/list
  const templatesList = exchanges.find(
    (ex) => ex.request.method === 'resources/templates/list' && !ex.response.error,
  );
  check(templatesList, 'Missing wire resources/templates/list exchange');
  const metricsTpl = templatesList.response.result?.resourceTemplates?.find(
    (t) => t.uriTemplate === 'app://metrics/{section}',
  );
  check(metricsTpl, 'resources/templates/list missing app://metrics/{section}');

  // resources/read: app://status
  const statusRead = exchanges.find(
    (ex) =>
      ex.request.method === 'resources/read' &&
      ex.request.params?.uri === 'app://status' &&
      !ex.response.error,
  );
  check(statusRead, 'Missing wire resources/read app://status exchange');
  const statusContent = statusRead.response.result?.contents?.[0];
  check(statusContent && typeof statusContent.text === 'string', 'resources/read app://status missing text');
  validateStatusJson(JSON.parse(statusContent.text), {
    exactHandledOps: requireExactOpsOnReads ? 1 : undefined,
    label: 'resources/read app://status',
  });

  // resources/read: app://badge.png
  const badgeRead = exchanges.find(
    (ex) =>
      ex.request.method === 'resources/read' &&
      ex.request.params?.uri === 'app://badge.png' &&
      !ex.response.error,
  );
  check(badgeRead, 'Missing wire resources/read app://badge.png exchange');
  const badgeContent = badgeRead.response.result?.contents?.[0];
  check(badgeContent?.mimeType === 'image/png', 'resources/read app://badge.png mimeType must be image/png');
  validatePngBlob(badgeContent?.blob, 'resources/read app://badge.png');

  // resources/read: app://metrics/runtime
  const metricsRead = exchanges.find(
    (ex) =>
      ex.request.method === 'resources/read' &&
      ex.request.params?.uri === 'app://metrics/runtime' &&
      !ex.response.error,
  );
  check(metricsRead, 'Missing wire resources/read app://metrics/runtime exchange');
  const metricsContent = metricsRead.response.result?.contents?.[0];
  check(metricsContent && typeof metricsContent.text === 'string', 'resources/read app://metrics/runtime missing text');
  const metricsJson = JSON.parse(metricsContent.text);
  check(metricsJson.section === 'runtime', 'resources/read app://metrics/runtime section must be runtime');
  check(
    Number.isInteger(metricsJson.uptime_ms) && metricsJson.uptime_ms >= 0,
    'resources/read app://metrics/runtime missing non-negative integer uptime_ms',
  );

  // prompts/list
  const promptsList = exchanges.find((ex) => ex.request.method === 'prompts/list' && !ex.response.error);
  check(promptsList, 'Missing wire prompts/list exchange');
  const explainPrompt = promptsList.response.result?.prompts?.find((p) => p.name === 'explain_status');
  check(explainPrompt, 'prompts/list missing explain_status');
  check(
    typeof explainPrompt.title === 'string' && explainPrompt.title.trim().length > 0,
    'prompts/list explain_status missing title',
  );
  check(
    explainPrompt.arguments?.some((a) => a.name === 'style'),
    'prompts/list explain_status missing style argument',
  );

  // prompts/get default
  const promptDefault = exchanges.find(
    (ex) =>
      ex.request.method === 'prompts/get' &&
      ex.request.params?.name === 'explain_status' &&
      (!ex.request.params?.arguments || Object.keys(ex.request.params.arguments).length === 0) &&
      !ex.response.error,
  );
  check(promptDefault, 'Missing wire prompts/get explain_status (default) exchange');
  const defaultMsg0 = promptDefault.response.result?.messages?.[0];
  check(defaultMsg0?.role === 'user', 'prompts/get default message[0].role must be user');
  const prefix = 'Explain this application status: ';
  check(
    typeof defaultMsg0?.content?.text === 'string' && defaultMsg0.content.text.startsWith(prefix),
    'prompts/get default missing expected text prefix',
  );
  validateStatusJson(JSON.parse(defaultMsg0.content.text.slice(prefix.length)), {
    exactHandledOps: requireExactOpsOnReads ? 1 : undefined,
    label: 'prompts/get explain_status (default)',
  });

  // prompts/get detailed
  const promptDetailed = exchanges.find(
    (ex) =>
      ex.request.method === 'prompts/get' &&
      ex.request.params?.name === 'explain_status' &&
      ex.request.params?.arguments?.style === 'detailed' &&
      !ex.response.error,
  );
  check(promptDetailed, 'Missing wire prompts/get explain_status (detailed) exchange');
  const detailedMsgs = promptDetailed.response.result?.messages;
  check(Array.isArray(detailedMsgs) && detailedMsgs.length === 2, 'prompts/get detailed must return 2 messages');
  const embedded = detailedMsgs.find((m) => m?.content?.type === 'resource');
  check(embedded, 'prompts/get detailed missing embedded resource block');
  check(
    typeof embedded.content.resource?.uri === 'string' && embedded.content.resource.uri.length > 0,
    'prompts/get detailed embedded resource missing uri',
  );
}

export function validatePythonEvidence(doc) {
  validateCommonEnvelope(doc, 'python-mcp-sdk');
  check(
    typeof doc.evidence.pythonVersion === 'string' && doc.evidence.pythonVersion.trim().length > 0,
    'Missing evidence.pythonVersion',
  );
  check(
    typeof doc.evidence.mcpSdkVersion === 'string' && doc.evidence.mcpSdkVersion.trim().length > 0,
    'Missing evidence.mcpSdkVersion',
  );
  check(/python/i.test(doc.lineageNote), 'Python lineageNote must identify independent Python implementation');

  const { exchanges, notifications, serverNotifications, unmatchedErrors } = pairExchanges(doc.transcript);
  check(unmatchedErrors.length === 0, `Found ${unmatchedErrors.length} unmatched JSON-RPC error(s)`);

  // Verify zero unexpected errors; only allow explicitly expected -32602 cursor negative controls.
  let verifiedInvalidCursorEx = null;
  let verifiedStaleCursorEx = null;
  for (const ex of exchanges) {
    if (ex.response.error !== undefined) {
      const isInvalidCursorNeg =
        ex.request.method === 'resources/list' &&
        ex.request.params?.cursor === INVALID_CURSOR_VALUE &&
        ex.response.error.code === INVALID_CURSOR_CODE &&
        ex.requestEntry.negativeControl === 'invalid-cursor' &&
        ex.responseEntry.negativeControl === 'invalid-cursor';
      const isStaleCursorNeg =
        ex.request.method === 'resources/list' &&
        typeof ex.request.params?.cursor === 'string' &&
        ex.request.params.cursor.length === 32 &&
        ex.response.error.code === INVALID_CURSOR_CODE &&
        ex.requestEntry.negativeControl === 'stale-cursor' &&
        ex.responseEntry.negativeControl === 'stale-cursor';
      check(
        isInvalidCursorNeg || isStaleCursorNeg,
        `Unexpected JSON-RPC error code ${ex.response.error.code} on ${ex.request.method}`,
      );
      if (isInvalidCursorNeg) verifiedInvalidCursorEx = ex;
      if (isStaleCursorNeg) verifiedStaleCursorEx = ex;
    }
  }

  // Initialize checks for both main and paginated sessions
  const mainInit = exchanges.find((ex) => ex.scope === 'session:main' && ex.request.method === 'initialize');
  validateInitializeExchange(mainInit, notifications, 'python/main');
  const paginatedInit = exchanges.find(
    (ex) => ex.scope === 'session:paginated' && ex.request.method === 'initialize',
  );
  validateInitializeExchange(paginatedInit, notifications, 'python/paginated');

  // Common v0.6.0 wire checks
  validateCommonCoreWireSurface(exchanges, { requireExactOpsOnReads: true });

  // v0.6.0 server-to-client notifications & session-control wire checks (main session)
  const mainServerNotifs = serverNotifications.filter((n) => n.scope === 'session:main');

  // 1. logging/setLevel -> strict {} + notifications/message threshold enforcement
  const setLevelEx = exchanges.find(
    (ex) =>
      ex.scope === 'session:main' &&
      ex.request.method === 'logging/setLevel' &&
      ex.request.params?.level === 'warning' &&
      !ex.response.error,
  );
  check(setLevelEx, 'Missing wire logging/setLevel warning exchange');
  check(
    setLevelEx.response.result &&
      typeof setLevelEx.response.result === 'object' &&
      !Array.isArray(setLevelEx.response.result) &&
      Object.keys(setLevelEx.response.result).length === 0,
    'logging/setLevel must return strict empty object {}',
  );

  // 2. notifications/progress on app.progress_demo ordered strictly before response
  const progressCall = exchanges.find(
    (ex) =>
      ex.scope === 'session:main' &&
      ex.request.method === 'tools/call' &&
      ex.request.params?.name === 'app.progress_demo' &&
      !ex.response.error,
  );
  check(progressCall, 'Missing wire tools/call app.progress_demo exchange');
  const progressToken = progressCall.request.params?._meta?.progressToken;
  check(progressToken !== undefined, 'tools/call app.progress_demo missing _meta.progressToken');
  const progressNotifs = mainServerNotifs.filter(
    (n) =>
      n.message.method === 'notifications/progress' &&
      n.index > progressCall.requestIndex &&
      n.index < progressCall.responseIndex,
  );
  check(
    progressNotifs.length >= 3,
    `Expected >= 3 notifications/progress before app.progress_demo response, got ${progressNotifs.length}`,
  );
  for (let i = 0; i < 3; ++i) {
    const p = progressNotifs[i].message.params;
    check(p?.progressToken === progressToken, 'notifications/progress token mismatch');
    check(p?.progress === i + 1, `notifications/progress[${i}].progress expected ${i + 1}`);
    check(p?.total === 3, `notifications/progress[${i}].total expected 3`);
    check(typeof p?.message === 'string' && p.message.length > 0, 'notifications/progress missing message');
  }

  // 3. notifications/message received for warning, zero debug messages after setLevel("warning")
  const logNotifsAfterSet = mainServerNotifs.filter(
    (n) => n.message.method === 'notifications/message' && n.index > setLevelEx.responseIndex,
  );
  check(
    logNotifsAfterSet.some(
      (n) =>
        n.message.params?.level === 'warning' &&
        n.message.params?.logger === 'python-interop' &&
        n.message.params?.data?.event === 'progress_demo_warning',
    ),
    'Missing expected warning notifications/message for python-interop',
  );
  check(
    !logNotifsAfterSet.some((n) => n.message.params?.level === 'debug'),
    'Unexpected debug notifications/message emitted after logging/setLevel warning',
  );

  // 4. resources/subscribe -> notifications/resources/updated (ordered after subscribe {}) -> resources/unsubscribe
  const subscribeEx = exchanges.find(
    (ex) =>
      ex.scope === 'session:main' &&
      ex.request.method === 'resources/subscribe' &&
      ex.request.params?.uri === 'app://status' &&
      !ex.response.error,
  );
  check(subscribeEx, 'Missing wire resources/subscribe app://status exchange');
  check(
    subscribeEx.response.result && Object.keys(subscribeEx.response.result).length === 0,
    'resources/subscribe must return strict empty object {}',
  );
  const unsubscribeEx = exchanges.find(
    (ex) =>
      ex.scope === 'session:main' &&
      ex.request.method === 'resources/unsubscribe' &&
      ex.request.params?.uri === 'app://status' &&
      !ex.response.error,
  );
  check(unsubscribeEx, 'Missing wire resources/unsubscribe app://status exchange');
  check(
    unsubscribeEx.response.result && Object.keys(unsubscribeEx.response.result).length === 0,
    'resources/unsubscribe must return strict empty object {}',
  );
  const resourceUpdatedNotifs = mainServerNotifs.filter(
    (n) => n.message.method === 'notifications/resources/updated',
  );
  check(
    resourceUpdatedNotifs.some(
      (n) =>
        n.message.params?.uri === 'app://status' &&
        n.index > subscribeEx.responseIndex &&
        n.index < unsubscribeEx.requestIndex,
    ),
    'Missing notifications/resources/updated for app://status between subscribe response and unsubscribe',
  );
  check(
    !resourceUpdatedNotifs.some((n) => n.index < subscribeEx.responseIndex),
    'notifications/resources/updated arrived before resources/subscribe response',
  );
  check(
    !resourceUpdatedNotifs.some((n) => n.index > unsubscribeEx.responseIndex),
    'notifications/resources/updated arrived after resources/unsubscribe response',
  );

  // 5. Dynamic tool mutation & notifications/tools/list_changed + app.dynamic_ping call
  const toolListChanged = mainServerNotifs.filter(
    (n) => n.message.method === 'notifications/tools/list_changed',
  );
  check(
    toolListChanged.length >= 2,
    `Expected >= 2 notifications/tools/list_changed (add + remove), got ${toolListChanged.length}`,
  );
  for (const n of toolListChanged) {
    check(
      n.message.params === undefined ||
        (typeof n.message.params === 'object' && Object.keys(n.message.params).length === 0),
      'notifications/tools/list_changed params must be omitted or {}',
    );
  }
  const dynPingCall = exchanges.find(
    (ex) =>
      ex.scope === 'session:main' &&
      ex.request.method === 'tools/call' &&
      ex.request.params?.name === 'app.dynamic_ping' &&
      !ex.response.error,
  );
  check(dynPingCall, 'Missing wire tools/call app.dynamic_ping exchange after dynamic registration');
  assert.deepEqual(
    dynPingCall.response.result?.structuredContent,
    { dynamic: true, ok: true },
    'app.dynamic_ping structuredContent mismatch',
  );

  // completion/complete checks
  const compResource = exchanges.find(
    (ex) =>
      ex.request.method === 'completion/complete' &&
      ex.request.params?.ref?.type === 'ref/resource' &&
      ex.request.params?.ref?.uri === 'app://metrics/{section}' &&
      ex.request.params?.argument?.name === 'section' &&
      ex.request.params?.argument?.value === 'r' &&
      !ex.response.error,
  );
  check(compResource, 'Missing wire completion/complete for ref/resource app://metrics/{section}');
  assert.deepEqual(
    compResource.response.result?.completion?.values,
    ['runtime'],
    'completion/complete ref/resource values must equal ["runtime"]',
  );

  const compPrompt = exchanges.find(
    (ex) =>
      ex.request.method === 'completion/complete' &&
      ex.request.params?.ref?.type === 'ref/prompt' &&
      ex.request.params?.ref?.name === 'explain_status' &&
      ex.request.params?.argument?.name === 'style' &&
      ex.request.params?.argument?.value === '' &&
      ex.request.params?.context?.arguments?.section === 'runtime' &&
      !ex.response.error,
  );
  check(compPrompt, 'Missing wire completion/complete for ref/prompt explain_status with context');
  assert.deepEqual(
    compPrompt.response.result?.completion?.values,
    ['brief', 'detailed'],
    'completion/complete ref/prompt values must equal ["brief", "detailed"]',
  );

  // Paginated resources/list checks (--page-size=1)
  const page1 = exchanges.find(
    (ex) =>
      ex.scope === 'session:paginated' &&
      ex.request.method === 'resources/list' &&
      !ex.request.params?.cursor &&
      !ex.response.error,
  );
  check(page1, 'Missing paginated resources/list page 1');
  check(
    Array.isArray(page1.response.result?.resources) && page1.response.result.resources.length === 1,
    'Paginated page 1 must return exactly 1 resource',
  );
  const nextCursor = page1.response.result?.nextCursor;
  check(
    typeof nextCursor === 'string' && nextCursor.length === 32,
    `Paginated page 1 nextCursor must be a 32-char string, got ${JSON.stringify(nextCursor)}`,
  );

  const page2 = exchanges.find(
    (ex) =>
      ex.scope === 'session:paginated' &&
      ex.request.method === 'resources/list' &&
      ex.request.params?.cursor === nextCursor &&
      !ex.response.error,
  );
  check(page2, 'Missing paginated resources/list page 2 using page 1 nextCursor');
  check(
    Array.isArray(page2.response.result?.resources) && page2.response.result.resources.length === 1,
    'Paginated page 2 must return exactly 1 resource',
  );
  check(
    page2.response.result?.nextCursor === undefined || page2.response.result?.nextCursor === null,
    'Paginated page 2 must not return a nextCursor',
  );

  const combinedUris = [
    page1.response.result.resources[0].uri,
    page2.response.result.resources[0].uri,
  ];
  assert.deepEqual(
    combinedUris,
    ['app://badge.png', 'app://status'],
    'Paginated resources/list combined URIs must equal ["app://badge.png", "app://status"]',
  );

  // Paginated session: dynamic resource list_changed + stale-cursor -32602 negative control
  const pagedServerNotifs = serverNotifications.filter((n) => n.scope === 'session:paginated');
  const pagedResListChanged = pagedServerNotifs.filter(
    (n) => n.message.method === 'notifications/resources/list_changed',
  );
  check(
    pagedResListChanged.length >= 2,
    `Expected >= 2 notifications/resources/list_changed in paginated session, got ${pagedResListChanged.length}`,
  );
  check(
    doc.negativeControls?.staleCursorErrorCode === INVALID_CURSOR_CODE,
    `negativeControls.staleCursorErrorCode must be ${INVALID_CURSOR_CODE}`,
  );
  check(
    verifiedStaleCursorEx !== null,
    'Missing wire -32602 stale-cursor negative control exchange in transcript',
  );

  // Negative control: invalid cursor MUST return -32602
  check(
    doc.negativeControls?.invalidCursorErrorCode === INVALID_CURSOR_CODE,
    `negativeControls.invalidCursorErrorCode must be ${INVALID_CURSOR_CODE}`,
  );
  check(
    verifiedInvalidCursorEx !== null,
    `Missing wire -32602 invalid-cursor negative control exchange in transcript`,
  );
  const negExchange = doc.negativeControls?.invalidCursorExchange;
  check(
    Array.isArray(negExchange) &&
      negExchange.some(
        (e) =>
          e.direction === 'client' &&
          e.message?.method === 'resources/list' &&
          e.message?.params?.cursor === INVALID_CURSOR_VALUE,
      ) &&
      negExchange.some(
        (e) => e.direction === 'server' && e.message?.error?.code === INVALID_CURSOR_CODE,
      ),
    'negativeControls.invalidCursorExchange must contain invalid-cursor request and -32602 error response',
  );
}

export function validateInspectorEvidence(doc) {
  validateCommonEnvelope(doc, 'mcp-inspector-cli');
  check(
    doc.evidence.inspectorVersion === EXPECTED_INSPECTOR_VERSION,
    `evidence.inspectorVersion must be ${EXPECTED_INSPECTOR_VERSION}, got ${doc.evidence.inspectorVersion}`,
  );
  check(
    typeof doc.evidence.inspectorClientSdkVersion === 'string' &&
      doc.evidence.inspectorClientSdkVersion.trim().length > 0,
    'Missing evidence.inspectorClientSdkVersion',
  );
  check(
    typeof doc.evidence.node === 'string' && doc.evidence.node.trim().length > 0,
    'Missing evidence.node',
  );
  check(
    /(?:typescript|@modelcontextprotocol\/client)/i.test(doc.lineageNote) &&
      /(?:lineage|shares|shared)/i.test(doc.lineageNote),
    'Inspector lineageNote must transparently disclose shared TypeScript SDK lineage',
  );

  check(
    Array.isArray(doc.invocations) && doc.invocations.length >= 10,
    'Inspector evidence must record all CLI invocations',
  );
  for (const inv of doc.invocations) {
    check(inv.exitCode === 0, `Inspector invocation ${inv.label} had non-zero exitCode ${inv.exitCode}`);
    check(Array.isArray(inv.command) && inv.command.length > 0, `Inspector invocation ${inv.label} missing command`);
  }

  const { exchanges, notifications, unmatchedErrors } = pairExchanges(doc.transcript);
  check(unmatchedErrors.length === 0, `Found ${unmatchedErrors.length} unmatched JSON-RPC error(s)`);
  for (const ex of exchanges) {
    check(
      ex.response.error === undefined,
      `Unexpected JSON-RPC error code ${ex.response.error?.code} on ${ex.request.method}`,
    );
  }

  const initExchanges = exchanges.filter((ex) => ex.request.method === 'initialize');
  check(initExchanges.length >= 1, 'Inspector transcript missing wire initialize exchange');
  for (const ex of initExchanges) {
    validateInitializeExchange(ex, notifications, `inspector/${ex.scope}`, {
      requireInspectorClient: true,
    });
  }

  validateCommonCoreWireSurface(exchanges, { requireExactOpsOnReads: false });

  const setLevelEx = exchanges.find(
    (ex) =>
      ex.request.method === 'logging/setLevel' &&
      ex.request.params?.level === 'warning' &&
      !ex.response.error,
  );
  check(setLevelEx, 'Inspector transcript missing wire logging/setLevel warning exchange');
  check(
    setLevelEx.response.result &&
      typeof setLevelEx.response.result === 'object' &&
      !Array.isArray(setLevelEx.response.result) &&
      Object.keys(setLevelEx.response.result).length === 0,
    'Inspector logging/setLevel must return strict empty object {}',
  );
}

// --- Synthetic fixtures & self-test ---

// Valid 68-byte 1x1 grayscale+alpha PNG
const VALID_PNG_BASE64 =
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNg+A8AAQIBANEay48AAAAASUVORK5CYII=';
const VALID_PNG_DATA_URI = `data:image/png;base64,${VALID_PNG_BASE64}`;
const VALID_SHA256 = 'a'.repeat(64);
const VALID_CURSOR = '0123456789abcdef0123456789abcdef';

function buildInitializeResult() {
  return {
    protocolVersion: EXPECTED_REVISION,
    serverInfo: {
      name: EXPECTED_SERVER_NAME,
      version: EXPECTED_SERVER_VERSION,
      title: 'Synapse Native Status Server',
      description: 'Reference native stdio MCP server for Synapse MCP',
      websiteUrl: 'https://github.com/ptai-eng/synapse-mcp',
      icons: [{ src: VALID_PNG_DATA_URI, mimeType: 'image/png' }],
    },
    instructions: 'Inspect server health via app.status, app://status, and explain_status.',
    capabilities: {
      tools: { listChanged: true },
      resources: { subscribe: true, listChanged: true },
      prompts: { listChanged: true },
      logging: {},
      completions: {},
    },
  };
}

function buildCoreServerPayloads(opsCount) {
  const statusObj = {
    uptime_ms: 42,
    handled_operations: opsCount,
    counter_scope: EXPECTED_COUNTER_SCOPE,
  };
  const statusJson = JSON.stringify(statusObj);
  return {
    toolsList: {
      tools: [
        {
          name: 'app.status',
          title: 'Application Status',
          description: 'Read current application status',
          inputSchema: { type: 'object', properties: {}, additionalProperties: false },
          outputSchema: {
            type: 'object',
            properties: {
              uptime_ms: { type: 'integer' },
              handled_operations: { type: 'integer' },
              counter_scope: { type: 'string' },
            },
            required: ['uptime_ms', 'handled_operations', 'counter_scope'],
          },
          annotations: { readOnlyHint: true },
          icons: [{ src: VALID_PNG_DATA_URI, mimeType: 'image/png' }],
        },
      ],
    },
    toolCall: {
      content: [{ type: 'text', text: JSON.stringify({ uptime_ms: 42, handled_operations: 1, counter_scope: EXPECTED_COUNTER_SCOPE }) }],
      structuredContent: { uptime_ms: 42, handled_operations: 1, counter_scope: EXPECTED_COUNTER_SCOPE },
    },
    resourcesList: {
      resources: [
        { uri: 'app://badge.png', name: 'Status Badge', mimeType: 'image/png', size: EXPECTED_PNG_SIZE },
        { uri: 'app://status', name: 'Application Status', mimeType: 'application/json' },
      ],
    },
    templatesList: {
      resourceTemplates: [
        {
          uriTemplate: 'app://metrics/{section}',
          name: 'Runtime Metrics',
          mimeType: 'application/json',
        },
      ],
    },
    readStatus: {
      contents: [{ uri: 'app://status', mimeType: 'application/json', text: statusJson }],
    },
    readBadge: {
      contents: [{ uri: 'app://badge.png', mimeType: 'image/png', blob: VALID_PNG_BASE64 }],
    },
    readMetrics: {
      contents: [
        {
          uri: 'app://metrics/runtime',
          mimeType: 'application/json',
          text: JSON.stringify({ section: 'runtime', uptime_ms: 42 }),
        },
      ],
    },
    promptsList: {
      prompts: [
        {
          name: 'explain_status',
          title: 'Explain Application Status',
          arguments: [{ name: 'style', required: false }],
        },
      ],
    },
    promptDefault: {
      messages: [
        {
          role: 'user',
          content: { type: 'text', text: `Explain this application status: ${statusJson}` },
        },
      ],
    },
    promptDetailed: {
      messages: [
        {
          role: 'user',
          content: { type: 'text', text: `Explain this application status in detail: ${statusJson}` },
        },
        {
          role: 'user',
          content: {
            type: 'resource',
            resource: { uri: 'app://status', mimeType: 'application/json', text: statusJson },
          },
        },
      ],
    },
  };
}

function buildSyntheticPythonEvidence() {
  const initResult = buildInitializeResult();
  const payloads = buildCoreServerPayloads(1);
  const transcript = [];
  const pushPair = (session, id, method, params, result) => {
    const req = { jsonrpc: '2.0', id, method };
    if (params !== undefined) req.params = params;
    transcript.push({ session, direction: 'client', message: req });
    transcript.push({ session, direction: 'server', message: { jsonrpc: '2.0', id, result } });
  };

  // Main session
  pushPair(
    'main',
    0,
    'initialize',
    {
      protocolVersion: EXPECTED_REVISION,
      capabilities: {},
      clientInfo: { name: 'synapse-python-interop', version: '0.6.0' },
    },
    initResult,
  );
  transcript.push({
    session: 'main',
    direction: 'client',
    message: { jsonrpc: '2.0', method: 'notifications/initialized' },
  });
  pushPair('main', 1, 'tools/list', undefined, payloads.toolsList);
  pushPair('main', 20, 'resources/subscribe', { uri: 'app://status' }, {});
  transcript.push({
    session: 'main',
    direction: 'client',
    message: { jsonrpc: '2.0', id: 2, method: 'tools/call', params: { name: 'app.status', arguments: {} } },
  });
  transcript.push({
    session: 'main',
    direction: 'server',
    message: { jsonrpc: '2.0', method: 'notifications/resources/updated', params: { uri: 'app://status' } },
  });
  transcript.push({
    session: 'main',
    direction: 'server',
    message: { jsonrpc: '2.0', id: 2, result: payloads.toolCall },
  });
  pushPair('main', 21, 'resources/unsubscribe', { uri: 'app://status' }, {});
  pushPair('main', 22, 'logging/setLevel', { level: 'warning' }, {});
  transcript.push({
    session: 'main',
    direction: 'client',
    message: {
      jsonrpc: '2.0',
      id: 23,
      method: 'tools/call',
      params: {
        name: 'app.progress_demo',
        arguments: { steps: 3, logger: 'python-interop' },
        _meta: { progressToken: 'py-tok-1' },
      },
    },
  });
  for (let step = 1; step <= 3; ++step) {
    transcript.push({
      session: 'main',
      direction: 'server',
      message: {
        jsonrpc: '2.0',
        method: 'notifications/progress',
        params: { progressToken: 'py-tok-1', progress: step, total: 3, message: `step ${step}/3` },
      },
    });
  }
  transcript.push({
    session: 'main',
    direction: 'server',
    message: {
      jsonrpc: '2.0',
      method: 'notifications/message',
      params: {
        level: 'warning',
        logger: 'python-interop',
        data: { event: 'progress_demo_warning', steps: 3 },
      },
    },
  });
  transcript.push({
    session: 'main',
    direction: 'server',
    message: {
      jsonrpc: '2.0',
      id: 23,
      result: {
        content: [{ type: 'text', text: '{"logs_emitted":1,"progress_emitted":3,"steps":3}' }],
        structuredContent: { steps: 3, progress_emitted: 3, logs_emitted: 1 },
      },
    },
  });
  transcript.push({
    session: 'main',
    direction: 'client',
    message: {
      jsonrpc: '2.0',
      id: 24,
      method: 'tools/call',
      params: { name: 'app.mutate_demo', arguments: { action: 'add_tool' } },
    },
  });
  transcript.push({
    session: 'main',
    direction: 'server',
    message: { jsonrpc: '2.0', method: 'notifications/tools/list_changed' },
  });
  transcript.push({
    session: 'main',
    direction: 'server',
    message: {
      jsonrpc: '2.0',
      id: 24,
      result: {
        content: [{ type: 'text', text: '{"action":"add_tool","applied":true}' }],
        structuredContent: { action: 'add_tool', applied: true },
      },
    },
  });
  pushPair(
    'main',
    25,
    'tools/call',
    { name: 'app.dynamic_ping', arguments: {} },
    {
      content: [{ type: 'text', text: '{"dynamic":true,"ok":true}' }],
      structuredContent: { dynamic: true, ok: true },
    },
  );
  transcript.push({
    session: 'main',
    direction: 'client',
    message: {
      jsonrpc: '2.0',
      id: 26,
      method: 'tools/call',
      params: { name: 'app.mutate_demo', arguments: { action: 'remove_tool' } },
    },
  });
  transcript.push({
    session: 'main',
    direction: 'server',
    message: { jsonrpc: '2.0', method: 'notifications/tools/list_changed' },
  });
  transcript.push({
    session: 'main',
    direction: 'server',
    message: {
      jsonrpc: '2.0',
      id: 26,
      result: {
        content: [{ type: 'text', text: '{"action":"remove_tool","applied":true}' }],
        structuredContent: { action: 'remove_tool', applied: true },
      },
    },
  });
  pushPair('main', 3, 'resources/list', undefined, payloads.resourcesList);
  pushPair('main', 4, 'resources/templates/list', undefined, payloads.templatesList);
  pushPair('main', 5, 'resources/read', { uri: 'app://status' }, payloads.readStatus);
  pushPair('main', 6, 'resources/read', { uri: 'app://badge.png' }, payloads.readBadge);
  pushPair('main', 7, 'resources/read', { uri: 'app://metrics/runtime' }, payloads.readMetrics);
  pushPair('main', 8, 'prompts/list', undefined, payloads.promptsList);
  pushPair('main', 9, 'prompts/get', { name: 'explain_status', arguments: {} }, payloads.promptDefault);
  pushPair(
    'main',
    10,
    'prompts/get',
    { name: 'explain_status', arguments: { style: 'detailed' } },
    payloads.promptDetailed,
  );
  pushPair(
    'main',
    11,
    'completion/complete',
    {
      ref: { type: 'ref/resource', uri: 'app://metrics/{section}' },
      argument: { name: 'section', value: 'r' },
    },
    { completion: { values: ['runtime'], total: 1, hasMore: false } },
  );
  pushPair(
    'main',
    12,
    'completion/complete',
    {
      ref: { type: 'ref/prompt', name: 'explain_status' },
      argument: { name: 'style', value: '' },
      context: { arguments: { section: 'runtime' } },
    },
    { completion: { values: ['brief', 'detailed'], total: 2, hasMore: false } },
  );

  // Paginated session
  pushPair(
    'paginated',
    0,
    'initialize',
    {
      protocolVersion: EXPECTED_REVISION,
      capabilities: {},
      clientInfo: { name: 'synapse-python-interop', version: '0.6.0' },
    },
    initResult,
  );
  transcript.push({
    session: 'paginated',
    direction: 'client',
    message: { jsonrpc: '2.0', method: 'notifications/initialized' },
  });
  pushPair('paginated', 1, 'resources/list', undefined, {
    resources: [payloads.resourcesList.resources[0]],
    nextCursor: VALID_CURSOR,
  });
  pushPair('paginated', 2, 'resources/list', { cursor: VALID_CURSOR }, {
    resources: [payloads.resourcesList.resources[1]],
  });
  transcript.push(
    {
      session: 'paginated',
      direction: 'client',
      message: {
        jsonrpc: '2.0',
        id: 10,
        method: 'tools/call',
        params: { name: 'app.mutate_demo', arguments: { action: 'add_resource' } },
      },
    },
    {
      session: 'paginated',
      direction: 'server',
      message: { jsonrpc: '2.0', method: 'notifications/resources/list_changed' },
    },
    {
      session: 'paginated',
      direction: 'server',
      message: {
        jsonrpc: '2.0',
        id: 10,
        result: {
          content: [{ type: 'text', text: '{"action":"add_resource","applied":true}' }],
          structuredContent: { action: 'add_resource', applied: true },
        },
      },
    },
  );
  const staleReq = {
    session: 'paginated',
    direction: 'client',
    negativeControl: 'stale-cursor',
    message: {
      jsonrpc: '2.0',
      id: 11,
      method: 'resources/list',
      params: { cursor: VALID_CURSOR },
    },
  };
  const staleResp = {
    session: 'paginated',
    direction: 'server',
    negativeControl: 'stale-cursor',
    message: {
      jsonrpc: '2.0',
      id: 11,
      error: { code: INVALID_CURSOR_CODE, message: 'Invalid pagination cursor' },
    },
  };
  transcript.push(staleReq, staleResp);
  transcript.push(
    {
      session: 'paginated',
      direction: 'client',
      message: {
        jsonrpc: '2.0',
        id: 12,
        method: 'tools/call',
        params: { name: 'app.mutate_demo', arguments: { action: 'remove_resource' } },
      },
    },
    {
      session: 'paginated',
      direction: 'server',
      message: { jsonrpc: '2.0', method: 'notifications/resources/list_changed' },
    },
    {
      session: 'paginated',
      direction: 'server',
      message: {
        jsonrpc: '2.0',
        id: 12,
        result: {
          content: [{ type: 'text', text: '{"action":"remove_resource","applied":true}' }],
          structuredContent: { action: 'remove_resource', applied: true },
        },
      },
    },
  );

  const negReq = {
    session: 'paginated',
    direction: 'client',
    negativeControl: 'invalid-cursor',
    message: {
      jsonrpc: '2.0',
      id: 3,
      method: 'resources/list',
      params: { cursor: INVALID_CURSOR_VALUE },
    },
  };
  const negResp = {
    session: 'paginated',
    direction: 'server',
    negativeControl: 'invalid-cursor',
    message: {
      jsonrpc: '2.0',
      id: 3,
      error: { code: INVALID_CURSOR_CODE, message: 'Invalid cursor' },
    },
  };
  transcript.push(negReq, negResp);

  return {
    schemaVersion: '1.0',
    runId: '00000000-0000-4000-8000-000000000001',
    status: 'passed',
    startedAt: '2026-12-27T00:00:00.000Z',
    finishedAt: '2026-12-27T00:00:01.000Z',
    host: 'python-mcp-sdk',
    lineageNote:
      'Independent Python MCP SDK implementation (distinct language, transport, and Pydantic JSON-RPC codec from the TypeScript SDK)',
    evidence: {
      host: 'python-mcp-sdk',
      server: 'native_status',
      binarySHA256: VALID_SHA256,
      pythonVersion: '3.13.5',
      mcpSdkVersion: '2.4.1',
      os: 'linux x86_64 6.6.0',
      compiler: 'GNU 13.3.0',
      standardLibrary: 'libstdc++ __GLIBCXX__=20240904',
      sourceCommit: 'e5c15e0',
      negotiatedRevision: EXPECTED_REVISION,
    },
    negativeControls: {
      invalidCursorErrorCode: INVALID_CURSOR_CODE,
      invalidCursorMessage: 'Invalid cursor',
      invalidCursorExchange: [negReq, negResp],
      staleCursorErrorCode: INVALID_CURSOR_CODE,
      staleCursorMessage: 'Invalid pagination cursor',
      staleCursorExchange: [staleReq, staleResp],
    },
    transcript,
  };
}

function buildSyntheticInspectorEvidence() {
  const initResult = buildInitializeResult();
  const payloads = buildCoreServerPayloads(0);
  const invocations = [];
  const transcript = [];

  const steps = [
    { label: 'initialize', method: 'initialize', params: null, output: initResult, wireMethod: null },
    { label: 'tools/list', method: 'tools/list', params: undefined, output: payloads.toolsList, wireMethod: 'tools/list' },
    {
      label: 'tools/call app.status',
      method: 'tools/call',
      params: { name: 'app.status', arguments: {} },
      output: payloads.toolCall,
      wireMethod: 'tools/call',
    },
    { label: 'resources/list', method: 'resources/list', params: undefined, output: payloads.resourcesList, wireMethod: 'resources/list' },
    {
      label: 'resources/templates/list',
      method: 'resources/templates/list',
      params: undefined,
      output: payloads.templatesList,
      wireMethod: 'resources/templates/list',
    },
    {
      label: 'resources/read app://status',
      method: 'resources/read',
      params: { uri: 'app://status' },
      output: payloads.readStatus,
      wireMethod: 'resources/read',
    },
    {
      label: 'resources/read app://badge.png',
      method: 'resources/read',
      params: { uri: 'app://badge.png' },
      output: payloads.readBadge,
      wireMethod: 'resources/read',
    },
    {
      label: 'resources/read app://metrics/runtime',
      method: 'resources/read',
      params: { uri: 'app://metrics/runtime' },
      output: payloads.readMetrics,
      wireMethod: 'resources/read',
    },
    { label: 'prompts/list', method: 'prompts/list', params: undefined, output: payloads.promptsList, wireMethod: 'prompts/list' },
    {
      label: 'prompts/get explain_status (default)',
      method: 'prompts/get',
      params: { name: 'explain_status', arguments: {} },
      output: payloads.promptDefault,
      wireMethod: 'prompts/get',
    },
    {
      label: 'prompts/get explain_status (detailed)',
      method: 'prompts/get',
      params: { name: 'explain_status', arguments: { style: 'detailed' } },
      output: payloads.promptDetailed,
      wireMethod: 'prompts/get',
    },
    {
      label: 'logging/setLevel warning',
      method: 'logging/setLevel',
      params: { level: 'warning' },
      output: {},
      wireMethod: 'logging/setLevel',
    },
  ];

  steps.forEach((step, idx) => {
    invocations.push({
      index: idx,
      label: step.label,
      method: step.method,
      command: [
        'mcp-inspector',
        '--cli',
        '--config',
        '<temp-config>',
        '--server',
        'native_status',
        '--protocol-era',
        'legacy',
        '--format',
        'json',
        '--quiet',
        '--method',
        step.method,
      ],
      exitCode: 0,
      output: step.output,
    });
    transcript.push(
      {
        invocationIndex: idx,
        invocationLabel: step.label,
        direction: 'client',
        message: {
          jsonrpc: '2.0',
          id: 0,
          method: 'initialize',
          params: {
            protocolVersion: EXPECTED_REVISION,
            capabilities: {},
            clientInfo: { name: 'inspector-cli', version: EXPECTED_INSPECTOR_VERSION },
          },
        },
      },
      {
        invocationIndex: idx,
        invocationLabel: step.label,
        direction: 'server',
        message: { jsonrpc: '2.0', id: 0, result: initResult },
      },
      {
        invocationIndex: idx,
        invocationLabel: step.label,
        direction: 'client',
        message: { jsonrpc: '2.0', method: 'notifications/initialized' },
      },
    );
    if (step.wireMethod) {
      const req = { jsonrpc: '2.0', id: 1, method: step.wireMethod };
      if (step.params !== undefined) req.params = step.params;
      transcript.push(
        {
          invocationIndex: idx,
          invocationLabel: step.label,
          direction: 'client',
          message: req,
        },
        {
          invocationIndex: idx,
          invocationLabel: step.label,
          direction: 'server',
          message: { jsonrpc: '2.0', id: 1, result: step.output },
        },
      );
    }
  });

  return {
    schemaVersion: '1.0',
    runId: '00000000-0000-4000-8000-000000000002',
    status: 'passed',
    startedAt: '2026-12-27T00:00:00.000Z',
    finishedAt: '2026-12-27T00:00:02.000Z',
    host: 'mcp-inspector-cli',
    lineageNote:
      'MCP Inspector 2.12.0 CLI shares upstream TypeScript MCP SDK lineage (@modelcontextprotocol/client 2.3.1 bundled inside Inspector, sharing lineage with workspace @modelcontextprotocol/client 2.4.0).',
    evidence: {
      host: 'mcp-inspector-cli',
      server: 'native_status',
      binarySHA256: VALID_SHA256,
      node: 'v24.22.1',
      inspectorVersion: EXPECTED_INSPECTOR_VERSION,
      inspectorClientSdkVersion: '2.3.1',
      workspaceClientSdkVersion: '2.4.0',
      os: 'linux x64 6.6.0',
      compiler: 'GNU 13.3.0',
      standardLibrary: 'libstdc++ __GLIBCXX__=20240904',
      sourceCommit: 'e5c15e0',
      negotiatedRevision: EXPECTED_REVISION,
    },
    invocations,
    transcript,
  };
}

function runSelfTest() {
  const validPy = buildSyntheticPythonEvidence();
  const validInsp = buildSyntheticInspectorEvidence();

  // Positive baselines MUST pass
  validatePythonEvidence(validPy);
  validateInspectorEvidence(validInsp);

  const mutations = [
    {
      name: 'missing initialize (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => !(e.session === 'main' && e.message.method === 'initialize'),
        );
      },
      expectPattern: /initialize/i,
    },
    {
      name: 'wrong revision 2025-03-26 (python)',
      target: 'python',
      mutate: (doc) => {
        const resp = doc.transcript.find(
          (e) => e.session === 'main' && e.direction === 'server' && e.message.id === 0,
        );
        resp.message.result.protocolVersion = '2025-03-26';
      },
      expectPattern: /2025-11-25/i,
    },
    {
      name: 'missing notifications/initialized (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => !(e.session === 'main' && e.message.method === 'notifications/initialized'),
        );
      },
      expectPattern: /notifications\/initialized/i,
    },
    {
      name: 'wrong serverInfo.version (python)',
      target: 'python',
      mutate: (doc) => {
        const resp = doc.transcript.find(
          (e) => e.session === 'main' && e.direction === 'server' && e.message.id === 0,
        );
        resp.message.result.serverInfo.version = '0.4.0';
      },
      expectPattern: /serverInfo\.version/i,
    },
    {
      name: 'missing outputSchema (python)',
      target: 'python',
      mutate: (doc) => {
        const resp = doc.transcript.find(
          (e) => e.session === 'main' && e.direction === 'server' && e.message.id === 1,
        );
        delete resp.message.result.tools[0].outputSchema;
      },
      expectPattern: /outputSchema/i,
    },
    {
      name: 'missing structuredContent (python)',
      target: 'python',
      mutate: (doc) => {
        const resp = doc.transcript.find(
          (e) => e.session === 'main' && e.direction === 'server' && e.message.id === 2,
        );
        delete resp.message.result.structuredContent;
      },
      expectPattern: /structuredContent/i,
    },
    {
      name: 'corrupted PNG blob magic (python)',
      target: 'python',
      mutate: (doc) => {
        const resp = doc.transcript.find(
          (e) => e.session === 'main' && e.direction === 'server' && e.message.id === 6,
        );
        resp.message.result.contents[0].blob = Buffer.alloc(68, 0x41).toString('base64');
      },
      expectPattern: /PNG magic/i,
    },
    {
      name: 'missing resources/templates/list (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => !(e.session === 'main' && (e.message.method === 'resources/templates/list' || e.message.id === 4)),
        );
      },
      expectPattern: /resources\/templates\/list/i,
    },
    {
      name: 'missing completion/complete (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => !(e.session === 'main' && (e.message.method === 'completion/complete' || e.message.id === 11 || e.message.id === 12)),
        );
      },
      expectPattern: /completion\/complete/i,
    },
    {
      name: 'missing pagination cursor (python)',
      target: 'python',
      mutate: (doc) => {
        const resp = doc.transcript.find(
          (e) => e.session === 'paginated' && e.direction === 'server' && e.message.id === 1,
        );
        delete resp.message.result.nextCursor;
      },
      expectPattern: /nextCursor/i,
    },
    {
      name: 'missing -32602 invalid cursor control (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter((e) => e.negativeControl !== 'invalid-cursor');
      },
      expectPattern: /-32602|invalid-cursor/i,
    },
    {
      name: 'unexpected JSON-RPC error -32603 (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript.push(
          {
            session: 'main',
            direction: 'client',
            message: { jsonrpc: '2.0', id: 99, method: 'tools/list' },
          },
          {
            session: 'main',
            direction: 'server',
            message: {
              jsonrpc: '2.0',
              id: 99,
              error: { code: -32603, message: 'Internal failure' },
            },
          },
        );
      },
      expectPattern: /-32603|Unexpected JSON-RPC error/i,
    },
    {
      name: 'leaked /home/user/ path (python)',
      target: 'python',
      mutate: (doc) => {
        doc.evidence.compiler = '/home/user/toolchain/g++ 13.3.0';
      },
      expectPattern: /Leaked local filesystem paths/i,
    },
    {
      name: 'leaked C:\\ path (inspector)',
      target: 'inspector',
      mutate: (doc) => {
        doc.invocations[0].command.push('C:\\Users\\dev\\native_status.exe');
      },
      expectPattern: /Leaked local filesystem paths/i,
    },
    {
      name: 'missing lineageNote (inspector)',
      target: 'inspector',
      mutate: (doc) => {
        doc.lineageNote = '';
      },
      expectPattern: /lineageNote/i,
    },
    {
      name: 'non-disclosing lineageNote (inspector)',
      target: 'inspector',
      mutate: (doc) => {
        doc.lineageNote = 'Totally independent host';
      },
      expectPattern: /TypeScript SDK lineage/i,
    },
    {
      name: 'unexpected JSON-RPC error -32603 (inspector)',
      target: 'inspector',
      mutate: (doc) => {
        doc.transcript.push(
          {
            invocationIndex: 1,
            invocationLabel: 'tools/list',
            direction: 'client',
            message: { jsonrpc: '2.0', id: 99, method: 'tools/list' },
          },
          {
            invocationIndex: 1,
            invocationLabel: 'tools/list',
            direction: 'server',
            message: {
              jsonrpc: '2.0',
              id: 99,
              error: { code: -32603, message: 'Internal error' },
            },
          },
        );
      },
      expectPattern: /-32603|Unexpected JSON-RPC error/i,
    },
    {
      name: 'missing notifications/progress (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => e.message?.method !== 'notifications/progress',
        );
      },
      expectPattern: /notifications\/progress/i,
    },
    {
      name: 'debug log emitted after setLevel warning (python)',
      target: 'python',
      mutate: (doc) => {
        const idx = doc.transcript.findIndex(
          (e) => e.session === 'main' && e.message?.method === 'notifications/message',
        );
        doc.transcript.splice(idx, 0, {
          session: 'main',
          direction: 'server',
          message: {
            jsonrpc: '2.0',
            method: 'notifications/message',
            params: { level: 'debug', logger: 'python-interop', data: { event: 'leaked' } },
          },
        });
      },
      expectPattern: /Unexpected debug notifications\/message/i,
    },
    {
      name: 'missing notifications/resources/updated (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => e.message?.method !== 'notifications/resources/updated',
        );
      },
      expectPattern: /notifications\/resources\/updated/i,
    },
    {
      name: 'notifications/resources/updated before subscribe response (python)',
      target: 'python',
      mutate: (doc) => {
        const subIdx = doc.transcript.findIndex(
          (e) => e.session === 'main' && e.message?.method === 'resources/subscribe',
        );
        doc.transcript.splice(subIdx, 0, {
          session: 'main',
          direction: 'server',
          message: {
            jsonrpc: '2.0',
            method: 'notifications/resources/updated',
            params: { uri: 'app://status' },
          },
        });
      },
      expectPattern: /arrived before resources\/subscribe response/i,
    },
    {
      name: 'missing notifications/tools/list_changed (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => e.message?.method !== 'notifications/tools/list_changed',
        );
      },
      expectPattern: /notifications\/tools\/list_changed/i,
    },
    {
      name: 'missing stale-cursor -32602 control (python)',
      target: 'python',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter((e) => e.negativeControl !== 'stale-cursor');
      },
      expectPattern: /stale-cursor/i,
    },
    {
      name: 'missing logging/setLevel (inspector)',
      target: 'inspector',
      mutate: (doc) => {
        doc.transcript = doc.transcript.filter(
          (e) => !(e.invocationLabel === 'logging/setLevel warning' && (e.message?.method === 'logging/setLevel' || e.message?.id === 1)),
        );
      },
      expectPattern: /logging\/setLevel/i,
    },
    {
      name: 'missing capabilities.resources.subscribe (inspector)',
      target: 'inspector',
      mutate: (doc) => {
        const resp = doc.transcript.find(
          (e) => e.invocationIndex === 0 && e.direction === 'server' && e.message?.id === 0,
        );
        delete resp.message.result.capabilities.resources.subscribe;
      },
      expectPattern: /resources\.subscribe/i,
    },
  ];

  let passedMutations = 0;
  for (const m of mutations) {
    const clone = structuredClone(m.target === 'python' ? validPy : validInsp);
    m.mutate(clone);
    let rejected = false;
    let errMsg = '';
    try {
      if (m.target === 'python') validatePythonEvidence(clone);
      else validateInspectorEvidence(clone);
    } catch (error) {
      rejected = true;
      errMsg = error instanceof Error ? error.message : String(error);
    }
    assert.ok(rejected, `Negative mutation NOT rejected: ${m.name}`);
    assert.match(
      errMsg,
      m.expectPattern,
      `Negative mutation "${m.name}" rejected with unexpected error: ${errMsg}`,
    );
    passedMutations += 1;
  }

  console.log(
    `PASS self-test: 2/2 valid synthetic fixtures accepted; ${passedMutations}/${mutations.length} negative mutations rejected.`,
  );
}

function checkFile(mode, filePath) {
  const absolute = resolve(filePath);
  const rawBytes = readFileSync(absolute);
  const sha256 = createHash('sha256').update(rawBytes).digest('hex');
  const doc = JSON.parse(rawBytes.toString('utf8'));
  if (mode === 'python') {
    validatePythonEvidence(doc);
  } else {
    validateInspectorEvidence(doc);
  }
  console.log(`PASS ${mode} transcript check (SHA-256: ${sha256})`);
}

function main(argv) {
  const usage =
    'Usage: node tests/interop/check-transcripts.mjs ' +
    '(--check-python <path> | --check-inspector <path> | --self-test)';
  if (argv.length === 1 && argv[0] === '--self-test') {
    runSelfTest();
    return;
  }
  if (argv.length === 2 && argv[0] === '--check-python') {
    checkFile('python', argv[1]);
    return;
  }
  if (argv.length === 2 && argv[0] === '--check-inspector') {
    checkFile('inspector', argv[1]);
    return;
  }
  throw new Error(usage);
}

try {
  main(process.argv.slice(2));
} catch (error) {
  console.error(`FAIL transcript check: ${error instanceof Error ? error.message : String(error)}`);
  process.exit(1);
}

import assert from 'node:assert/strict';
import { readFileSync, writeFileSync, mkdirSync, existsSync } from 'node:fs';
import { dirname, isAbsolute } from 'node:path';
import { release } from 'node:os';
import { createInterface } from 'node:readline';
import { fileURLToPath } from 'node:url';
import { execFile } from 'node:child_process';
import { createHash, randomUUID } from 'node:crypto';
import { Client } from '@modelcontextprotocol/client';
import { StdioClientTransport } from '@modelcontextprotocol/client/stdio';

const REVISION = '2025-11-25';
const PNG_MAGIC = Buffer.from([0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A]);
if (process.argv[2] === '--wrong-server' || process.argv[2] === '--failed-server') {
  if (process.env.SYNAPSE_INTEROP_TEST_STUBBORN === '1') setInterval(() => {}, 1000);
  createInterface({ input: process.stdin }).on('line', line => {
    const m = JSON.parse(line);
    if (m.method === 'initialize') console.log(JSON.stringify({jsonrpc:'2.0', id:m.id, result:{protocolVersion:process.argv[2] === '--wrong-server' ? '2025-03-26' : REVISION, capabilities:{tools:{}}, serverInfo:{name:'negative-fixture',version:'1'}}}));
    if (m.method === 'tools/list') console.log(JSON.stringify({jsonrpc:'2.0',id:m.id,error:{code:-32603,message:'fixture operation failure'}}));
  });
} else {
  const args = process.argv.slice(2);
  const wrong = args[0] === '--wrong-revision';
  const failed = args[0] === '--failed-operation';
  const command = wrong || failed ? process.execPath : args[0];
  const serverArgs = wrong || failed ? [fileURLToPath(import.meta.url), wrong ? '--wrong-server' : '--failed-server'] : [];
  const transcript = [];
  let inner;
  let client;
  let transport;
  let closePromise;
  let childPid;
  let resolveChildClosed;
  const childClosed = new Promise(resolve => { resolveChildClosed = resolve; });
  let pagedChildPid;
  let pagedChildClosed;
  let deadlinePromise;
  const metadataChildren = new Set();
  function executeMetadata(file, parameters) {
    return new Promise((resolve, reject) => {
      const subprocess = execFile(file, parameters, {encoding:'utf8', timeout:5000, killSignal:'SIGKILL', windowsHide:true},
        (error, stdout) => error ? reject(error) : resolve(stdout));
      const entry = {subprocess};
      entry.closed = new Promise(resolve => subprocess.once('close', () => { metadataChildren.delete(entry); resolve(); }));
      metadataChildren.add(entry);
    });
  }
  const evidence = {runId:randomUUID(), status:'running', startedAt:new Date().toISOString(), evidence:{node:process.version, os:`${process.platform} ${process.arch} ${release()}`, compiler:args[1], server:command, buildSource:'unknown: binary build provenance was not captured; runtimeCheckout describes only the current checkout'}, transcript};
  function saveEvidence() {
    if (args[4]) { mkdirSync(dirname(args[4]), {recursive:true}); writeFileSync(args[4], JSON.stringify(evidence, null, 2) + '\n'); }
  }
  saveEvidence();
  async function failDeadline() {
    evidence.status = 'failed'; evidence.error = 'Overall timeout';
    process.exitCode = 1;
    evidence.deadlineCleanup = {trackedPid:childPid ?? null, transportPid:inner?.pid ?? null, signalSent:false};
    if (childPid) {
      try { process.kill(childPid, 'SIGKILL'); evidence.deadlineCleanup.signalSent = true; }
      catch (error) { evidence.deadlineCleanup.error = String(error); }
    }
    // Keep this parent alive until the killed child is reaped. Reserve one
    // second inside the 15-second overall budget for this bounded drain.
    const drains = evidence.deadlineCleanup.trackedPid ? [childClosed] : [];
    if (pagedChildPid) {
      try { process.kill(pagedChildPid, 'SIGKILL'); } catch {}
      if (pagedChildClosed) drains.push(pagedChildClosed);
    }
    for (const entry of metadataChildren) {
      try { entry.subprocess.kill('SIGKILL'); } catch {}
      drains.push(entry.closed);
    }
    if (drains.length) {
      let drainTimer;
      try {
        evidence.deadlineCleanup.reaped = await Promise.race([
          Promise.all(drains).then(() => true),
          new Promise(resolve => { drainTimer = setTimeout(() => resolve(false), 1000); })
        ]);
      } finally { clearTimeout(drainTimer); }
    }
    evidence.finishedAt = new Date().toISOString();
    try { saveEvidence(); } catch (error) { console.error('Evidence write failure:', error); }
    console.error(evidence.error); process.exit(1);
  }
  const triggerDeadline = () => deadlinePromise ??= failDeadline();
  const watchdog = setTimeout(triggerDeadline, 14000);
  try {
    assert.ok(command && isAbsolute(command), 'absolute server binary path required');
    assert.ok(existsSync(command), 'server binary does not exist');
    evidence.evidence.binarySHA256 = createHash('sha256').update(readFileSync(command)).digest('hex');
    const pkg = JSON.parse(readFileSync(new URL('./node_modules/@modelcontextprotocol/client/package.json', import.meta.url)));
    evidence.evidence.sdk = pkg.version;
    assert.equal(pkg.version, '2.4.0');
    assert.equal(process.version, 'v24.22.1');
    inner = new StdioClientTransport({ command, args: serverArgs, stderr:'inherit', env: (wrong || failed) && process.env.SYNAPSE_INTEROP_TEST_STUBBORN === '1' ? {SYNAPSE_INTEROP_TEST_STUBBORN:'1'} : undefined });
    transport = {
      onmessage: undefined, onerror: undefined, onclose: undefined,
      start() {
        inner.onmessage = (message, extra) => { transcript.push({ direction:'server', message }); this.onmessage?.(message, extra); };
        inner.onerror = error => this.onerror?.(error);
        inner.onclose = () => { childPid = undefined; resolveChildClosed(); this.onclose?.(); };
        return inner.start().then(() => { childPid = inner.pid; if (process.env.SYNAPSE_INTEROP_TEST_PID_FILE) writeFileSync(process.env.SYNAPSE_INTEROP_TEST_PID_FILE, String(childPid)); });
      },
      send(message, options) { transcript.push({ direction:'client', message }); return inner.send(message, options); },
      close() {
        if (!closePromise) {
          closePromise = inner.close();
          // Deterministically exercise the real deadline handler only after
          // SDK.close has cleared its PID getter, independently of startup speed.
          if (failed && process.env.SYNAPSE_INTEROP_TEST_DEADLINE_ON_CLOSE === '1') queueMicrotask(triggerDeadline);
        }
        return closePromise;
      },
      setProtocolVersion(version) { return inner.setProtocolVersion?.(version); }
    };
    client = new Client({name:'synapse-interop',version:'1.0.0'}, {versionNegotiation:{mode:'legacy'}, supportedProtocolVersions:[REVISION]});
    const opts = {timeout:5000};
    const logNotifications = [];
    const resourceUpdates = [];
    let toolListChangedCount = 0;
    let resourceListChangedCount = 0;
    client.setNotificationHandler('notifications/message', notification => { logNotifications.push(notification.params); });
    client.setNotificationHandler('notifications/resources/updated', notification => { resourceUpdates.push(notification.params); });
    client.setNotificationHandler('notifications/tools/list_changed', () => { toolListChangedCount += 1; });
    client.setNotificationHandler('notifications/resources/list_changed', () => { resourceListChangedCount += 1; });
    await client.connect(transport, opts);
    const init = transcript.find(e => e.direction === 'client' && e.message.method === 'initialize');
    assert.equal(init?.message.params.protocolVersion, REVISION);
    const reply = transcript.find(e => e.direction === 'server' && e.message.id === init.message.id);
    assert.equal(reply?.message.result?.protocolVersion, REVISION);
    assert.ok(transcript.some(e => e.direction === 'client' && e.message.method === 'notifications/initialized'));
    if (!wrong && !failed) {
      const initResult = reply.message.result;
      assert.equal(initResult.serverInfo?.name, 'native-status');
      assert.equal(initResult.serverInfo?.version, '0.7.0');
      assert.equal(typeof initResult.serverInfo?.title, 'string');
      assert.ok(initResult.serverInfo.title.length > 0);
      assert.ok(Array.isArray(initResult.serverInfo?.icons) && initResult.serverInfo.icons.length >= 1);
      assert.equal(typeof initResult.instructions, 'string');
      assert.ok(initResult.instructions.length > 0);
      for (const cap of ['tools', 'resources', 'prompts', 'completions', 'logging']) {
        assert.ok(
          initResult.capabilities?.[cap] &&
          typeof initResult.capabilities[cap] === 'object' &&
          !Array.isArray(initResult.capabilities[cap]),
          `missing capability ${cap}`
        );
      }
      assert.equal(initResult.capabilities.tools.listChanged, true);
      assert.equal(initResult.capabilities.resources.listChanged, true);
      assert.equal(initResult.capabilities.resources.subscribe, true);
      assert.equal(initResult.capabilities.prompts.listChanged, true);
    }
    const tools = await client.listTools({}, opts);
    const statusTool = tools.tools.find(t => t.name === 'app.status');
    assert.ok(statusTool);
    assert.ok(statusTool.outputSchema && typeof statusTool.outputSchema === 'object');
    assert.equal(statusTool.annotations?.readOnlyHint, true);
    assert.ok(Array.isArray(statusTool.icons) && statusTool.icons.length >= 1);
    if (!wrong && !failed) {
      await client.subscribeResource({uri:'app://status'}, opts);
    }
    const result = await client.callTool({name:'app.status',arguments:{}}, opts);
    assert.notEqual(result.isError, true);
    assert.ok(result.structuredContent && typeof result.structuredContent === 'object');
    const state = JSON.parse(result.content.find(c => c.type === 'text').text);
    assert.equal(state.handled_operations, 1);
    assert.equal(state.counter_scope, 'app.status tool invocations');
    assert.ok(Number.isInteger(state.uptime_ms) && state.uptime_ms >= 0);
    assert.deepEqual(result.structuredContent, state);
    if (!wrong && !failed) {
      await Promise.resolve();
      assert.equal(resourceUpdates.length, 1);
      assert.equal(resourceUpdates[0]?.uri, 'app://status');
      await client.unsubscribeResource({uri:'app://status'}, opts);
      const notifyAfterUnsub = await client.callTool({name:'app.mutate_demo', arguments:{action:'notify_status'}}, opts);
      await Promise.resolve();
      assert.equal(notifyAfterUnsub.structuredContent?.applied, false);
      assert.equal(resourceUpdates.length, 1);

      await client.setLoggingLevel('warning', opts);
      const progressEvents = [];
      const progressStartIdx = transcript.length;
      const progressRes = await client.callTool(
        {name:'app.progress_demo', arguments:{steps:3, logger:'ts-interop'}},
        {...opts, onprogress: p => progressEvents.push(p)}
      );
      await Promise.resolve();
      assert.equal(progressRes.structuredContent?.progress_emitted, 3);
      assert.equal(progressRes.structuredContent?.logs_emitted, 1);
      // Verify exact 3/3 wire notifications/progress strictly ahead of the response.
      // (@modelcontextprotocol/client 2.4.0 defers _onnotification via microtask while
      // _onresponse synchronously deletes _progressHandlers when lines share a read chunk.)
      const progressSlice = transcript.slice(progressStartIdx);
      const progressReq = progressSlice.find(e => e.direction === 'client' && e.message.method === 'tools/call' && e.message.params?.name === 'app.progress_demo');
      assert.ok(progressReq?.message?.params?._meta?.progressToken !== undefined);
      const progressRespIdx = progressSlice.findIndex(e => e.direction === 'server' && e.message.id === progressReq.message.id);
      assert.ok(progressRespIdx > 0);
      const wireProgress = progressSlice
        .slice(0, progressRespIdx)
        .filter(e => e.direction === 'server' && e.message.method === 'notifications/progress')
        .map(e => e.message.params);
      assert.equal(wireProgress.length, 3);
      assert.deepEqual(wireProgress.map(p => p.progress), [1, 2, 3]);
      assert.deepEqual(wireProgress.map(p => p.total), [3, 3, 3]);
      assert.equal(wireProgress[2].message, 'step 3/3');
      for (const ev of progressEvents) {
        assert.equal(ev.total, 3);
        assert.ok([1, 2, 3].includes(ev.progress));
      }
      assert.equal(logNotifications.length, 1);
      assert.equal(logNotifications[0].level, 'warning');
      assert.equal(logNotifications[0].logger, 'ts-interop');
      assert.equal(logNotifications[0].data?.event, 'progress_demo_warning');

      const addToolRes = await client.callTool({name:'app.mutate_demo', arguments:{action:'add_tool'}}, opts);
      await Promise.resolve();
      assert.equal(addToolRes.structuredContent?.applied, true);
      assert.equal(toolListChangedCount, 1);
      const toolsAfterAdd = await client.listTools({}, opts);
      assert.ok(toolsAfterAdd.tools.some(t => t.name === 'app.dynamic_ping'));
      const dynPing = await client.callTool({name:'app.dynamic_ping', arguments:{}}, opts);
      assert.deepEqual(dynPing.structuredContent, {dynamic:true, ok:true});
      const removeToolRes = await client.callTool({name:'app.mutate_demo', arguments:{action:'remove_tool'}}, opts);
      await Promise.resolve();
      assert.equal(removeToolRes.structuredContent?.applied, true);
      assert.equal(toolListChangedCount, 2);
      const toolsAfterRemove = await client.listTools({}, opts);
      assert.ok(!toolsAfterRemove.tools.some(t => t.name === 'app.dynamic_ping'));
      assert.equal(resourceListChangedCount, 0);
    }
    const resources = await client.listResources({}, opts);
    assert.ok(resources.resources.some(r => r.uri === 'app://status'));
    const badgeMeta = resources.resources.find(r => r.uri === 'app://badge.png');
    assert.ok(badgeMeta);
    assert.equal(badgeMeta.mimeType, 'image/png');
    assert.equal(badgeMeta.size, 68);
    const templates = await client.listResourceTemplates({}, opts);
    assert.ok(templates.resourceTemplates.some(t => t.uriTemplate === 'app://metrics/{section}'));
    const resource = await client.readResource({uri:'app://status'}, opts);
    const snapshot = JSON.parse(resource.contents[0].text);
    assert.equal(snapshot.handled_operations, state.handled_operations);
    assert.equal(snapshot.counter_scope, state.counter_scope);
    assert.ok(snapshot.uptime_ms >= state.uptime_ms);
    const badgeRead = await client.readResource({uri:'app://badge.png'}, opts);
    assert.equal(badgeRead.contents[0].mimeType, 'image/png');
    assert.equal(typeof badgeRead.contents[0].blob, 'string');
    const badgeBytes = Buffer.from(badgeRead.contents[0].blob, 'base64');
    assert.equal(badgeBytes.length, 68);
    assert.ok(badgeBytes.subarray(0, 8).equals(PNG_MAGIC));
    const runtimeRead = await client.readResource({uri:'app://metrics/runtime'}, opts);
    const runtimeMetrics = JSON.parse(runtimeRead.contents[0].text);
    assert.equal(runtimeMetrics.section, 'runtime');
    assert.ok(Number.isInteger(runtimeMetrics.uptime_ms) && runtimeMetrics.uptime_ms >= state.uptime_ms);
    const prompts = await client.listPrompts({}, opts);
    const explainPrompt = prompts.prompts.find(p => p.name === 'explain_status');
    assert.ok(explainPrompt);
    assert.equal(typeof explainPrompt.title, 'string');
    assert.ok(explainPrompt.title.length > 0);
    assert.ok(explainPrompt.arguments?.some(a => a.name === 'style'));
    const prompt = await client.getPrompt({name:'explain_status',arguments:{}}, opts);
    assert.equal(prompt.messages[0].role, 'user');
    assert.match(prompt.messages[0].content.text, /^Explain this application status: /);
    const promptState = JSON.parse(prompt.messages[0].content.text.slice('Explain this application status: '.length));
    assert.equal(promptState.handled_operations, state.handled_operations);
    assert.equal(promptState.counter_scope, state.counter_scope);
    assert.ok(promptState.uptime_ms >= snapshot.uptime_ms);
    const detailedPrompt = await client.getPrompt({name:'explain_status',arguments:{style:'detailed'}}, opts);
    assert.equal(detailedPrompt.messages.length, 2);
    assert.equal(detailedPrompt.messages[0].role, 'user');
    assert.match(detailedPrompt.messages[0].content.text, /^Explain this application status: /);
    assert.equal(detailedPrompt.messages[1].role, 'assistant');
    assert.equal(detailedPrompt.messages[1].content.type, 'resource');
    assert.equal(detailedPrompt.messages[1].content.resource.uri, 'app://status');
    assert.equal(detailedPrompt.messages[1].content.resource.mimeType, 'application/json');
    const embeddedState = JSON.parse(detailedPrompt.messages[1].content.resource.text);
    assert.equal(embeddedState.handled_operations, state.handled_operations);
    const resComp = await client.complete({
      ref: {type:'ref/resource', uri:'app://metrics/{section}'},
      argument: {name:'section', value:'r'}
    }, opts);
    assert.deepEqual(resComp.completion.values, ['runtime']);
    assert.equal(resComp.completion.total, 1);
    assert.equal(resComp.completion.hasMore, false);
    const promptComp = await client.complete({
      ref: {type:'ref/prompt', name:'explain_status'},
      argument: {name:'style', value:''},
      context: {arguments:{section:'runtime'}}
    }, opts);
    assert.deepEqual(promptComp.completion.values, ['brief', 'detailed']);
    assert.equal(promptComp.completion.total, 2);
    assert.equal(promptComp.completion.hasMore, false);
    if (!wrong && !failed) {
      const paginatedTranscript = [];
      let resolvePagedClosed;
      pagedChildClosed = new Promise(resolve => { resolvePagedClosed = resolve; });
      const pagedInner = new StdioClientTransport({ command, args:['--page-size=1'], stderr:'inherit' });
      let pagedClosePromise;
      const pagedTransport = {
        onmessage: undefined, onerror: undefined, onclose: undefined,
        start() {
          pagedInner.onmessage = (message, extra) => { paginatedTranscript.push({ direction:'server', message }); this.onmessage?.(message, extra); };
          pagedInner.onerror = error => this.onerror?.(error);
          pagedInner.onclose = () => { pagedChildPid = undefined; resolvePagedClosed(); this.onclose?.(); };
          return pagedInner.start().then(() => { pagedChildPid = pagedInner.pid; });
        },
        send(message, options) { paginatedTranscript.push({ direction:'client', message }); return pagedInner.send(message, options); },
        close() {
          if (!pagedClosePromise) pagedClosePromise = pagedInner.close();
          return pagedClosePromise;
        },
        setProtocolVersion(version) { return pagedInner.setProtocolVersion?.(version); }
      };
      const pagedClient = new Client({name:'synapse-interop-paged',version:'1.0.0'}, {versionNegotiation:{mode:'legacy'}, supportedProtocolVersions:[REVISION]});
      let pagedResListChanged = 0;
      pagedClient.setNotificationHandler('notifications/resources/list_changed', () => { pagedResListChanged += 1; });
      try {
        await pagedClient.connect(pagedTransport, opts);
        const page1 = await pagedClient.request({method:'resources/list', params:{}}, opts);
        assert.equal(page1.resources.length, 1);
        assert.equal(typeof page1.nextCursor, 'string');
        assert.ok(page1.nextCursor.length > 0);
        const page2 = await pagedClient.listResources({cursor:page1.nextCursor}, opts);
        assert.equal(page2.resources.length, 1);
        assert.equal(page2.nextCursor, undefined);
        assert.deepEqual([page1.resources[0].uri, page2.resources[0].uri], ['app://badge.png', 'app://status']);
        const stalePage1 = await pagedClient.request({method:'resources/list', params:{}}, opts);
        assert.equal(typeof stalePage1.nextCursor, 'string');
        const addRes = await pagedClient.callTool({name:'app.mutate_demo', arguments:{action:'add_resource'}}, opts);
        await Promise.resolve();
        assert.equal(addRes.structuredContent?.applied, true);
        assert.equal(pagedResListChanged, 1);
        await assert.rejects(
          () => pagedClient.listResources({cursor:stalePage1.nextCursor}, opts),
          err => err?.code === -32602
        );
        const remRes = await pagedClient.callTool({name:'app.mutate_demo', arguments:{action:'remove_resource'}}, opts);
        await Promise.resolve();
        assert.equal(remRes.structuredContent?.applied, true);
        assert.equal(pagedResListChanged, 2);
        await assert.rejects(
          () => pagedClient.listResources({cursor:'invalid-cursor-not-32-chars'}, opts),
          err => err?.code === -32602
        );
      } finally {
        await pagedTransport.close();
        pagedChildPid = undefined;
        pagedChildClosed = undefined;
      }
      evidence.paginatedTranscript = paginatedTranscript;
    }
    assert.ok(args[1] && args[2] && args[3] && args[5], 'compiler, standard library, source directory and Git executable required');
    const git = async (...gitArgs) => {
      const prefix = process.env.SYNAPSE_INTEROP_TEST_GIT_SCRIPT ? [process.env.SYNAPSE_INTEROP_TEST_GIT_SCRIPT] : [];
      // Async subprocesses keep the overall watchdog effective during metadata
      // reads; a stalled Git/probe cannot block the deadline's cleanup handler.
      return (await executeMetadata(args[5], [...prefix, '-C', args[3], ...gitArgs])).trim();
    };
    evidence.evidence.runtimeCheckout = {commit:await git('rev-parse', 'HEAD'), dirty:!!(await git('status', '--porcelain'))};
    assert.ok(isAbsolute(args[2]), 'absolute environment probe path required');
    evidence.evidence.standardLibrary = (await executeMetadata(args[2], [])).trim();
    assert.match(evidence.evidence.standardLibrary, /^(MSVC STL _MSVC_STL_VERSION=\d+; _MSVC_STL_UPDATE=\d+|libstdc\+\+ __GLIBCXX__=\d+|libc\+\+ _LIBCPP_VERSION=\d+)$/);
    evidence.evidence.negotiatedRevision = reply.message.result.protocolVersion;
    // Success is finalized only once required cleanup has also completed.
  } catch (error) {
    console.error('Interop failure:', error.stack || error);
    evidence.status = 'failed'; evidence.error = String(error);
    process.exitCode = 1;
  } finally {
    if (inner) {
      try {
        await transport.close();
        if (deadlinePromise) await deadlinePromise;
        if (process.env.SYNAPSE_INTEROP_TEST_CLEANUP_FAILURE === '1') throw new Error('fixture cleanup failure');
      } catch (error) {
        console.error('Cleanup failure:', error);
        evidence.status = 'failed'; evidence.cleanupError = String(error); process.exitCode = 1;
      }
    }
    evidence.finishedAt = new Date().toISOString();
    if (evidence.status === 'running') evidence.status = 'passed';
    try { saveEvidence(); } catch (error) { console.error('Evidence write failure:', error); process.exitCode = 1; }
    console.log(JSON.stringify(evidence, null, 2));
    clearTimeout(watchdog);
  }
}

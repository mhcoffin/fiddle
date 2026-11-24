import assert from 'node:assert/strict';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';

import {
  DoricoRcClient,
  loadSavedToken,
  saveToken,
} from './dorico_rc.mjs';
import {
  callAgentControl,
  checkChairsForTests,
  evalJs,
  instrumentMatches,
} from './fiddle_bridge.mjs';
import {
  checkDoricoPlaybackOptionsXml,
  loadIndex,
  parseArgs,
  selectTests,
} from './run_dorico.mjs';

class FakeWebSocket {
  static script = null;

  constructor(url) {
    this.url = url;
    this.listeners = new Map();
    this.sent = [];
    this.closed = false;
    queueMicrotask(() => {
      if (FakeWebSocket.script) FakeWebSocket.script(this);
      else this._emit('open', {});
    });
  }

  addEventListener(type, fn) {
    if (!this.listeners.has(type)) this.listeners.set(type, []);
    this.listeners.get(type).push(fn);
  }

  _emit(type, ev) {
    for (const fn of (this.listeners.get(type) || [])) fn(ev);
  }

  receive(obj) {
    this._emit('message', { data: JSON.stringify(obj) });
  }

  send(raw) {
    const parsed = JSON.parse(raw);
    this.sent.push(parsed);
    if (this.onClientSend) this.onClientSend(parsed);
  }

  close(code = 1000) {
    if (this.closed) return;
    this.closed = true;
    this._emit('close', { code });
  }
}

test('parseArgs parses flags, test IDs, and --dorico-file overrides', () => {
  const opts = parseArgs([
    '--close-existing',
    '--keep-open',
    '--apply-template=playbacktemplate.custom',
    '--dorico-file', 'percussion-techniques=./marked.dorico',
    '--settle-ms', '1500',
    '--tail-ms=500',
    '--fail-fast',
    '--json',
    '-v',
    'basic-rhythm',
    'horn',
  ]);
  assert.equal(opts.closeExisting, true);
  assert.equal(opts.keepOpen, true);
  assert.equal(opts.applyTemplateMode, 'always');
  assert.equal(opts.templateId, 'playbacktemplate.custom');
  assert.equal(opts.doricoFiles['percussion-techniques'], path.resolve('./marked.dorico'));
  assert.equal(opts.settleMs, 1500);
  assert.equal(opts.tailMs, 500);
  assert.equal(opts.failFast, true);
  assert.equal(opts.json, true);
  assert.equal(opts.verbose, true);
  assert.deepEqual(opts.testIds, ['basic-rhythm', 'horn']);
});

test('parseArgs rejects invalid flags and malformed values', () => {
  assert.throws(() => parseArgs(['--bogus']), /Unknown option/);
  assert.throws(() => parseArgs(['--settle-ms', 'abc']), /Invalid integer/);
  assert.throws(() => parseArgs(['--dorico-file', 'missing-equals']), /expects <test-id>=<path>/);
});

test('selectTests skips by_hand tests by default and enforces override when explicitly named', () => {
  const all = loadIndex();
  assert.ok(all.length >= 13);

  const def = selectTests(all, parseArgs([]));
  assert.equal(def.skippedManual.length, 1);
  assert.equal(def.skippedManual[0].id, 'percussion-techniques');
  assert.equal(def.selected.length, all.length - 1);

  // Naming percussion-techniques without --dorico-file or --include-manual throws
  assert.throws(
    () => selectTests(all, parseArgs(['percussion-techniques'])),
    /hand-applied marks/
  );

  // Providing --dorico-file allows selecting it
  const withOverride = selectTests(
    all,
    parseArgs(['--dorico-file', 'percussion-techniques=/tmp/pt.dorico', 'percussion-techniques'])
  );
  assert.deepEqual(withOverride.selected.map((t) => t.id), ['percussion-techniques']);

  // Unknown test throws
  assert.throws(() => selectTests(all, parseArgs(['nonexistent'])), /Unknown score test/);
});

test('checkDoricoPlaybackOptionsXml flags non-deterministic playback defaults', () => {
  const clean = `
    <playbackOptions>
      <dynamicsOptions>
        <dynamicHumanisePercent>int: 0</dynamicHumanisePercent>
        <primaryBeatStressDelta>double: 0</primaryBeatStressDelta>
        <beatStressDelta>double: 0</beatStressDelta>
        <unpitchedPercussionDynamicHumanisePercent>int: 0</unpitchedPercussionDynamicHumanisePercent>
        <unpitchedPercussionPrimaryBeatStressDelta>double: 0</unpitchedPercussionPrimaryBeatStressDelta>
        <unpitchedPercussionBeatStressDelta>double: 0</unpitchedPercussionBeatStressDelta>
      </dynamicsOptions>
      <timingOptions>
        <timingHumanisePercent>int: 0</timingHumanisePercent>
        <timingHumaniseEndOffsetsPercent>int: 0</timingHumaniseEndOffsetsPercent>
        <useMaximumDurationForStaccatoPlayingTechnique>bool: false</useMaximumDurationForStaccatoPlayingTechnique>
      </timingOptions>
    </playbackOptions>
  `;
  assert.deepEqual(checkDoricoPlaybackOptionsXml(clean), []);

  const dirty = clean
    .replace('<useMaximumDurationForStaccatoPlayingTechnique>bool: false</useMaximumDurationForStaccatoPlayingTechnique>',
             '<useMaximumDurationForStaccatoPlayingTechnique>bool: true</useMaximumDurationForStaccatoPlayingTechnique>')
    .replace('<timingHumanisePercent>int: 0</timingHumanisePercent>',
             '<timingHumanisePercent>int: 5</timingHumanisePercent>');
  const warnings = checkDoricoPlaybackOptionsXml(dirty);
  assert.equal(warnings.length, 2);
  assert.ok(warnings.some((w) => w.includes('useMaximumDurationForStaccatoPlayingTechnique')));
  assert.ok(warnings.some((w) => w.includes('timingHumanisePercent')));
});

test('instrumentMatches and checkChairsForTests match ScoreTest.h prefix semantics', () => {
  assert.equal(instrumentMatches('instrument.pitchedpercussion.marimba.4.3oct', 'instrument.pitchedpercussion.marimba'), true);
  assert.equal(instrumentMatches('instrument.strings.violin', 'instrument.strings.violin'), true);
  assert.equal(instrumentMatches('instrument.strings.viola', 'instrument.strings.violin'), false);

  const chairs = [
    { instrumentEntityId: 'instrument.strings.violin', layers: [{}] },
    { instrumentEntityId: 'instrument.pitchedpercussion.marimba.4.3oct', layers: [{}] },
    { instrumentEntityId: 'instrument.orchestral.unpitched.hihat', layers: [] },
  ];
  const tests = [
    {
      instruments: [
        'instrument.strings.violin',
        'instrument.pitchedpercussion.marimba',
        'instrument.orchestral.unpitched.hihat',
        'instrument.brass.horn.f',
      ],
    },
  ];
  const check = checkChairsForTests(chairs, tests);
  assert.deepEqual(check.missing, ['instrument.brass.horn.f']);
  assert.deepEqual(check.withoutLayers, ['instrument.orchestral.unpitched.hihat']);
});

test('DoricoRcClient performs handshake, persists token, merges delta status, and avoids close race', async () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'dorico-rc-test-'));
  const tokenPath = path.join(tmpDir, 'token.json');

  let approvalNotified = false;
  FakeWebSocket.script = (ws) => {
    ws.onClientSend = (msg) => {
      if (msg.message === 'connect') {
        assert.equal(msg.clientName, 'Test Client');
        assert.equal(msg.sessionToken, undefined);
        queueMicrotask(() => ws.receive({ message: 'sessiontoken', sessionToken: 'tok-abc-123' }));
      } else if (msg.message === 'acceptsessiontoken') {
        assert.equal(msg.sessionToken, 'tok-abc-123');
        queueMicrotask(() => ws.receive({ message: 'response', code: 'kConnected' }));
      } else if (msg.message === 'getstatus') {
        queueMicrotask(() => ws.receive({
          message: 'status',
          hasScore: false,
          inPlayback: false,
          activatedForPlayback: false,
        }));
      } else if (msg.message === 'command' && msg.command.startsWith('File.Open?')) {
        queueMicrotask(() => {
          ws.receive({ message: 'response', code: 'kOK' });
          // Incremental delta status updates: activeOpenScoreID first, then activatedForPlayback.
          ws.receive({ message: 'status', hasScore: true, activeOpenScoreID: 7 });
          ws.receive({ message: 'status', activatedForPlayback: true });
        });
      } else if (msg.message === 'command' && msg.command.startsWith('File.CloseProject?')) {
        // Send status hasScore=false BEFORE kOK to verify no race condition.
        queueMicrotask(() => {
          ws.receive({ message: 'status', hasScore: false });
          ws.receive({ message: 'response', code: 'kOK' });
        });
      }
    };
    ws._emit('open', {});
  };

  try {
    const client = new DoricoRcClient({
      clientName: 'Test Client',
      tokenPath,
      WebSocketImpl: FakeWebSocket,
      onApprovalRequired: () => { approvalNotified = true; },
    });

    await client.connect();
    assert.equal(approvalNotified, true);
    assert.equal(loadSavedToken(tokenPath, 'Test Client'), 'tok-abc-123');
    assert.equal(client.status.hasScore, false);

    // openScore merges delta pushes cleanly
    // Also stub subsequent getStatus response to return merged fields:
    const prevSend = client.ws.onClientSend;
    client.ws.onClientSend = (msg) => {
      if (msg.message === 'getstatus' && client.status.hasScore) {
        queueMicrotask(() => client.ws.receive({
          message: 'status',
          hasScore: true,
          activeOpenScoreID: 7,
          activatedForPlayback: true,
          inPlayback: false,
        }));
      } else {
        prevSend(msg);
      }
    };

    const opened = await client.openScore('/tmp/demo.musicxml');
    assert.equal(opened.activeOpenScoreID, 7);
    assert.equal(opened.activatedForPlayback, true);

    await client.closeProject(7, { save: false });
    assert.equal(client.status.hasScore, false);
    assert.equal(client.status.activeOpenScoreID, undefined);
    assert.equal(client.status.activatedForPlayback, undefined);

    // openScore rejects paths containing Dorico command delimiters (&, ?, =)
    await assert.rejects(
      () => client.openScore('/tmp/Perc & Kit.dorico'),
      /cannot accept/
    );

    await client.disconnect();

    // Second connection reuses saved token without prompting
    saveToken(tokenPath, 'Test Client', 'tok-abc-123');
    let secondPrompted = false;
    FakeWebSocket.script = (ws) => {
      ws.onClientSend = (msg) => {
        if (msg.message === 'connect') {
          assert.equal(msg.sessionToken, 'tok-abc-123');
          queueMicrotask(() => ws.receive({ message: 'response', code: 'kConnected' }));
        } else if (msg.message === 'getstatus') {
          queueMicrotask(() => ws.receive({ message: 'status', hasScore: false }));
        }
      };
      ws._emit('open', {});
    };

    const client2 = new DoricoRcClient({
      clientName: 'Test Client',
      tokenPath,
      WebSocketImpl: FakeWebSocket,
      onApprovalRequired: () => { secondPrompted = true; },
    });
    await client2.connect();
    assert.equal(secondPrompted, false);
    await client2.disconnect();
  } finally {
    FakeWebSocket.script = null;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test('DoricoRcClient.openScore succeeds when Dorico omits unchanged activatedForPlayback in delta', async () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'fiddle-rc-delta-'));
  const tokenPath = path.join(tmpDir, 'token.json');
  saveToken(tokenPath, 'Delta Client', 'tok-delta');

  let scoreOpen = false;
  FakeWebSocket.script = (ws) => {
    ws.onClientSend = (msg) => {
      if (msg.message === 'connect') {
        queueMicrotask(() => ws.receive({ message: 'response', code: 'kConnected' }));
      } else if (msg.message === 'getstatus') {
        queueMicrotask(() => ws.receive({
          message: 'status',
          hasScore: scoreOpen,
          ...(scoreOpen ? { activeOpenScoreID: 6 } : {}),
          // Real Dorico reports activatedForPlayback: true even when hasScore is false.
          activatedForPlayback: true,
        }));
      } else if (msg.message === 'command' && msg.command.startsWith('File.Open?')) {
        scoreOpen = true;
        queueMicrotask(() => {
          ws.receive({ message: 'response', code: 'kOK' });
          // Delta omits activatedForPlayback because Dorico's value stayed true.
          ws.receive({ message: 'status', hasScore: true, activeOpenScoreID: 6 });
        });
      }
    };
    ws._emit('open', {});
  };

  try {
    const client = new DoricoRcClient({
      clientName: 'Delta Client',
      tokenPath,
      WebSocketImpl: FakeWebSocket,
    });
    await client.connect();
    const opened = await client.openScore('/tmp/articulations.musicxml', { timeoutMs: 2_000 });
    assert.equal(opened.hasScore, true);
    assert.equal(opened.activeOpenScoreID, 6);
    assert.equal(opened.activatedForPlayback, true);
    await client.disconnect();
  } finally {
    FakeWebSocket.script = null;
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test('FiddleBridge.finishScoreTest raises error even if last_run still holds a previous run', async () => {
  const { FiddleBridge } = await import('./fiddle_bridge.mjs');
  let seq = 0;
  let state = {
    armed: false,
    last_run: { test_id: 'basic-rhythm', run_id: 'basic-rhythm-1', pass: true },
    error: '',
  };

  const server = net.createServer((socket) => {
    let buf = Buffer.alloc(0);
    socket.on('data', (chunk) => {
      buf = Buffer.concat([buf, chunk]);
      if (buf.length >= 4) {
        const len = buf.readUInt32LE(0);
        if (buf.length >= 4 + len) {
          const script = buf.subarray(4, 4 + len).toString('utf8');
          let reply;
          if (script.includes('__fiddleScoreRunnerHooked')) {
            reply = true;
          } else if (script === 'window.__fiddleScoreRunnerSeq || 0') {
            reply = seq;
          } else if (script.includes('"finishScoreTest"')) {
            seq++;
            state = {
              armed: false,
              last_run: { test_id: 'basic-rhythm', run_id: 'basic-rhythm-1', pass: true },
              error: 'No score test is armed',
            };
            reply = true;
          } else if (script.includes('window.__fiddleScoreRunnerState')) {
            reply = { seq, state };
          } else {
            reply = null;
          }
          const body = Buffer.from('OK:' + JSON.stringify(reply), 'utf8');
          const hdr = Buffer.alloc(4);
          hdr.writeUInt32LE(body.length, 0);
          socket.end(Buffer.concat([hdr, body]));
        }
      }
    });
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();
  try {
    const bridge = new FiddleBridge({ port });
    await assert.rejects(
      () => bridge.finishScoreTest({ testId: 'horn', previousRunId: 'basic-rhythm-1' }),
      /No score test is armed/
    );
  } finally {
    await new Promise((r) => server.close(r));
  }
});

test('evalJs frames 4-byte LE requests and decodes OK:/ERROR: responses', async () => {
  const server = net.createServer((socket) => {
    let buf = Buffer.alloc(0);
    socket.on('data', (chunk) => {
      buf = Buffer.concat([buf, chunk]);
      if (buf.length >= 4) {
        const len = buf.readUInt32LE(0);
        if (buf.length >= 4 + len) {
          const script = buf.subarray(4, 4 + len).toString('utf8');
          const replyStr = script === 'fail()'
            ? 'ERROR:boom'
            : 'OK:' + JSON.stringify({ echoed: script });
          const body = Buffer.from(replyStr, 'utf8');
          const hdr = Buffer.alloc(4);
          hdr.writeUInt32LE(body.length, 0);
          socket.end(Buffer.concat([hdr, body]));
        }
      }
    });
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();
  try {
    const ok = await evalJs('1+1', { port });
    assert.deepEqual(ok, { echoed: '1+1' });
    await assert.rejects(() => evalJs('fail()', { port }), /boom/);
  } finally {
    await new Promise((r) => server.close(r));
  }
});

test('callAgentControl sends authenticated JSON line and returns result', async () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'fiddle-agent-test-'));
  const descPath = path.join(tmpDir, 'agent-control.json');

  const server = net.createServer((socket) => {
    let line = '';
    socket.on('data', (chunk) => {
      line += chunk.toString('utf8');
      const nl = line.indexOf('\n');
      if (nl >= 0) {
        const req = JSON.parse(line.slice(0, nl));
        assert.equal(req.token, 'secret-tok');
        assert.equal(req.method, 'status');
        socket.end(JSON.stringify({ id: req.id, ok: true, result: { doricoConnected: true } }) + '\n');
      }
    });
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();
  fs.writeFileSync(descPath, JSON.stringify({
    schemaVersion: 1,
    transport: 'tcp',
    host: '127.0.0.1',
    port,
    token: 'secret-tok',
    pid: process.pid,
  }));

  try {
    const res = await callAgentControl('status', {}, { descriptorFile: descPath });
    assert.deepEqual(res, { doricoConnected: true });
  } finally {
    await new Promise((r) => server.close(r));
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test('parseArgs accepts --cancel-armed and ScoreTestUi exposes the headless handlers', () => {
  assert.equal(parseArgs([]).cancelArmed, false);
  assert.equal(parseArgs(['--cancel-armed']).cancelArmed, true);

  const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..', '..');
  const handlers = fs.readFileSync(path.join(repoRoot, 'Source/Server/ScoreTestUi.cpp'), 'utf8');
  for (const message of ['requestScoreTests', 'armScoreTest', 'finishScoreTest', 'cancelScoreTest']) {
    assert.match(handlers, new RegExp(`registerHandler\\("${message}"`));
  }
  for (const removed of ['openScoreTestScore', 'revealScoreTestScore', 'revealScoreTestRun', 'copyScoreTestText']) {
    assert.doesNotMatch(handlers, new RegExp(removed));
  }
});


import crypto from 'node:crypto';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';

export const DEFAULT_FIDDLE_JS_PORT = 9223;
export const DEFAULT_FIDDLE_HOST = '127.0.0.1';

export function defaultAgentControlPath(env = process.env) {
  if (env.FIDDLE_AGENT_CONTROL_FILE) return env.FIDDLE_AGENT_CONTROL_FILE;
  if (process.platform === 'darwin') {
    return path.join(os.homedir(), 'Library', 'Application Support', 'Fiddle', 'agent-control.json');
  }
  const dataRoot = env.XDG_DATA_HOME || path.join(os.homedir(), '.local', 'share');
  return path.join(dataRoot, 'Fiddle', 'agent-control.json');
}

export function evalJs(script, { host = DEFAULT_FIDDLE_HOST, port = DEFAULT_FIDDLE_JS_PORT, timeoutMs = 8_000 } = {}) {
  return new Promise((resolve, reject) => {
    let settled = false;
    const finish = (err, val) => {
      if (settled) return;
      settled = true;
      client.destroy();
      if (err) reject(err);
      else resolve(val);
    };

    const client = net.createConnection({ host, port }, () => {
      const payload = Buffer.from(script, 'utf8');
      const header = Buffer.alloc(4);
      header.writeUInt32LE(payload.length, 0);
      client.write(Buffer.concat([header, payload]));
    });

    let chunks = Buffer.alloc(0);
    client.on('data', (chunk) => {
      chunks = Buffer.concat([chunks, chunk]);
      if (chunks.length >= 4) {
        const expectedLen = chunks.readUInt32LE(0);
        if (chunks.length >= 4 + expectedLen) {
          const raw = chunks.subarray(4, 4 + expectedLen).toString('utf8');
          if (raw.startsWith('ERROR:')) {
            finish(new Error(`Fiddle WebView JS error: ${raw.slice(6).trim()}`));
          } else if (raw.startsWith('OK:')) {
            const body = raw.slice(3);
            if (body === '' || body === 'undefined') {
              finish(null, undefined);
            } else {
              try {
                finish(null, JSON.parse(body));
              } catch {
                finish(null, body);
              }
            }
          } else {
            finish(null, raw);
          }
        }
      }
    });

    client.on('end', () => {
      if (!settled) finish(new Error('Fiddle WebView bridge closed before returning a complete response.'));
    });
    client.on('error', (err) => {
      finish(new Error(`Could not connect to FiddleServer WebView bridge at ${host}:${port} (${err.code || err.message}). Is FiddleServer running?`));
    });
    client.setTimeout(timeoutMs, () => {
      finish(new Error(`Timed out after ${timeoutMs} ms waiting for FiddleServer WebView bridge (${host}:${port}).`));
    });
  });
}

export function callAgentControl(method, params = {}, { descriptorFile = defaultAgentControlPath(), timeoutMs = 8_000 } = {}) {
  let desc;
  try {
    desc = JSON.parse(fs.readFileSync(descriptorFile, 'utf8'));
  } catch {
    return Promise.resolve(null);
  }
  if (!desc || desc.schemaVersion !== 1 || desc.transport !== 'tcp' || !desc.port || !desc.token) {
    return Promise.resolve(null);
  }

  return new Promise((resolve, reject) => {
    const id = crypto.randomUUID();
    let settled = false;
    let buf = '';
    const finish = (err, val) => {
      if (settled) return;
      settled = true;
      sock.destroy();
      if (err) reject(err);
      else resolve(val);
    };

    const sock = net.createConnection({ host: desc.host || '127.0.0.1', port: desc.port }, () => {
      sock.write(JSON.stringify({ id, token: desc.token, method, params }) + '\n');
    });
    sock.setTimeout(timeoutMs, () => finish(new Error(`Fiddle agent control timed out on ${method}.`)));
    sock.on('error', () => finish(null, null));
    sock.on('data', (chunk) => {
      buf += chunk.toString('utf8');
      const nl = buf.indexOf('\n');
      if (nl < 0) return;
      try {
        const msg = JSON.parse(buf.slice(0, nl));
        if (msg.id !== id) return finish(new Error('Fiddle agent control returned mismatched response ID.'));
        if (!msg.ok) return finish(new Error(msg.error || `Fiddle agent control rejected ${method}.`));
        finish(null, msg.result);
      } catch (err) {
        finish(err);
      }
    });
    sock.on('end', () => {
      if (!settled) finish(null, null);
    });
  });
}

export function instrumentMatches(chairInstrument, partInstrument) {
  if (!chairInstrument || !partInstrument) return false;
  return chairInstrument === partInstrument || chairInstrument.startsWith(partInstrument + '.');
}

/**
 * Checks whether Fiddle's current chairs cover every instrument required by `tests`.
 * Returns { missing: string[], withoutLayers: string[] }.
 */
export function checkChairsForTests(chairs, tests) {
  const needed = new Set();
  for (const t of tests) {
    for (const inst of (t.instruments || [])) needed.add(inst);
  }
  const missing = [];
  const withoutLayers = [];
  for (const inst of [...needed].sort()) {
    const matching = (chairs || []).filter((c) => instrumentMatches(c.instrumentEntityId, inst));
    if (matching.length === 0) {
      missing.push(inst);
    } else if (!matching.some((c) => (c.layers?.length ?? 0) > 0)) {
      withoutLayers.push(inst);
    }
  }
  return { missing, withoutLayers };
}

/**
 * Drives FiddleServer's ScoreTest recorder via the local WebView JS bridge
 * (port 9223) and reads preflight status/chairs via agent-control.json.
 */
export class FiddleBridge {
  constructor(options = {}) {
    this.host = options.host || DEFAULT_FIDDLE_HOST;
    this.port = options.port ?? DEFAULT_FIDDLE_JS_PORT;
    this.descriptorFile = options.descriptorFile || defaultAgentControlPath();
    this._hooked = false;
  }

  async _eval(script, timeoutMs = 8_000) {
    return await evalJs(script, { host: this.host, port: this.port, timeoutMs });
  }

  async ensureHook() {
    if (this._hooked) return;
    await this._eval(`(() => {
      if (!window.__JUCE__ || !window.__JUCE__.backend || typeof window.__JUCE__.backend.emitEvent !== "function") {
        throw new Error("window.__JUCE__.backend.emitEvent is unavailable in Fiddle WebView");
      }
      if (!window.__fiddleScoreRunnerHooked) {
        const orig = window.__dispatchFromCpp;
        window.__fiddleScoreRunnerSeq = 0;
        window.__fiddleScoreRunnerState = null;
        window.__dispatchFromCpp = function(msg) {
          if (msg && msg.type === "scoreTestState") {
            window.__fiddleScoreRunnerState = msg.data;
            window.__fiddleScoreRunnerSeq++;
          }
          if (typeof orig === "function") return orig.apply(this, arguments);
        };
        window.__fiddleScoreRunnerHooked = true;
      }
      return true;
    })()`);
    this._hooked = true;
  }

  async _dispatchAndWait(type, payload, pred, { label = type, timeoutMs = 10_000, throwOnError = true } = {}) {
    await this.ensureHook();
    const beforeSeq = await this._eval('window.__fiddleScoreRunnerSeq || 0');
    await this._eval(`(() => {
      window.__JUCE__.backend.emitEvent("__juce__invoke", {
        name: "dispatchMessage",
        params: [{ type: ${JSON.stringify(type)}, payload: ${JSON.stringify(payload)} }],
        resultId: Math.floor(Math.random() * 1000000),
      });
      return true;
    })()`);

    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      const snap = await this._eval('({ seq: window.__fiddleScoreRunnerSeq || 0, state: window.__fiddleScoreRunnerState })');
      if (snap && snap.seq > beforeSeq && snap.state) {
        if (throwOnError && snap.state.error) {
          throw new Error(`Fiddle reported score test error on ${label}: ${snap.state.error}`);
        }
        if (!pred || pred(snap.state)) return snap.state;
      }
      await new Promise((r) => setTimeout(r, 75));
    }
    throw new Error(`Timed out after ${timeoutMs} ms waiting for Fiddle scoreTestState after ${label}.`);
  }

  async requestScoreTests() {
    return await this._dispatchAndWait('requestScoreTests', [], () => true, {
      label: 'requestScoreTests',
      throwOnError: false,
    });
  }

  async armScoreTest(testId) {
    return await this._dispatchAndWait(
      'armScoreTest',
      [testId],
      (s) => s.armed === true && s.armed_test === testId,
      { label: `armScoreTest(${testId})` }
    );
  }

  async finishScoreTest({ testId = null, previousRunId = null } = {}) {
    return await this._dispatchAndWait(
      'finishScoreTest',
      [],
      (s) => (
        s.armed === false &&
        Boolean(s.last_run) &&
        (!testId || s.last_run.test_id === testId) &&
        (!previousRunId || s.last_run.run_id !== previousRunId)
      ),
      { label: testId ? `finishScoreTest(${testId})` : 'finishScoreTest', timeoutMs: 15_000 }
    );
  }

  async cancelScoreTest() {
    try {
      return await this._dispatchAndWait(
        'cancelScoreTest',
        [],
        (s) => s.armed === false,
        { label: 'cancelScoreTest', timeoutMs: 5_000, throwOnError: false }
      );
    } catch {
      return null;
    }
  }

  async getAgentStatus() {
    return await callAgentControl('status', {}, { descriptorFile: this.descriptorFile });
  }

  async getChairs() {
    return await callAgentControl('chairs.get', {}, { descriptorFile: this.descriptorFile });
  }
}

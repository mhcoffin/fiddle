import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';

export const DEFAULT_DORICO_HOST = '127.0.0.1';
export const DEFAULT_DORICO_PORT = 4560;
export const DEFAULT_CLIENT_NAME = 'Fiddle Score Test Runner';
export const HANDSHAKE_VERSION = '1.0';

export function defaultTokenPath(env = process.env) {
  if (env.FIDDLE_DORICO_RC_TOKEN_FILE) return env.FIDDLE_DORICO_RC_TOKEN_FILE;
  if (process.platform === 'darwin') {
    return path.join(os.homedir(), 'Library', 'Application Support', 'Fiddle', 'dorico-rc-token.json');
  }
  const dataRoot = env.XDG_DATA_HOME || path.join(os.homedir(), '.local', 'share');
  return path.join(dataRoot, 'Fiddle', 'dorico-rc-token.json');
}

export function loadSavedToken(tokenPath, clientName) {
  try {
    const raw = fs.readFileSync(tokenPath, 'utf8').trim();
    if (!raw) return null;
    if (raw.startsWith('{')) {
      const parsed = JSON.parse(raw);
      if (parsed && typeof parsed.sessionToken === 'string' && parsed.sessionToken) {
        if (!parsed.clientName || parsed.clientName === clientName) {
          return parsed.sessionToken;
        }
      }
      return null;
    }
    // Plain-text token fallback (e.g. --token-file pointing to a raw token file).
    return raw;
  } catch {
    return null;
  }
}

export function saveToken(tokenPath, clientName, sessionToken) {
  fs.mkdirSync(path.dirname(tokenPath), { recursive: true });
  const payload = JSON.stringify({
    clientName,
    handshakeVersion: HANDSHAKE_VERSION,
    sessionToken,
  }, null, 2) + '\n';
  fs.writeFileSync(tokenPath, payload, { mode: 0o600 });
}

/**
 * Minimal client for Dorico's local Remote Control WebSocket API
 * (ws://127.0.0.1:4560). Maintains merged status across Dorico's delta pushes
 * and serializes request/response exchanges.
 */
export class DoricoRcClient {
  constructor(options = {}) {
    this.host = options.host || DEFAULT_DORICO_HOST;
    this.port = options.port ?? DEFAULT_DORICO_PORT;
    this.clientName = options.clientName || DEFAULT_CLIENT_NAME;
    this.tokenPath = options.tokenPath || defaultTokenPath();
    this.verbose = Boolean(options.verbose);
    this.log = options.log || ((line) => process.stderr.write(line + '\n'));
    this.onApprovalRequired = options.onApprovalRequired || (() => {
      this.log(`Waiting for approval in Dorico: click Allow for "${this.clientName}"...`);
    });
    this.WebSocketImpl = options.WebSocketImpl || globalThis.WebSocket;

    this.ws = null;
    this.connected = false;
    this.status = {};
    this._messageWaiters = [];
    this._stateWaiters = [];
    this._requestQueue = Promise.resolve();
  }

  _debug(msg) {
    if (this.verbose) this.log(`[dorico] ${msg}`);
  }

  async connect({ approvalTimeoutMs = 120_000, connectTimeoutMs = 10_000 } = {}) {
    if (typeof this.WebSocketImpl !== 'function') {
      throw new Error('Global WebSocket is unavailable; Node.js 22+ is required.');
    }

    const savedToken = loadSavedToken(this.tokenPath, this.clientName);
    if (savedToken) {
      try {
        await this._connectOnce({ token: savedToken, timeoutMs: connectTimeoutMs, connectTimeoutMs });
        return;
      } catch (err) {
        if (!err.tokenRejected) throw err;
        this._debug('Saved session token was rejected; retrying interactive handshake.');
      }
    }

    this.onApprovalRequired(this.clientName);
    await this._connectOnce({ token: null, timeoutMs: approvalTimeoutMs, connectTimeoutMs });
  }

  async _connectOnce({ token, timeoutMs, connectTimeoutMs = 10_000 }) {
    const url = `ws://${this.host}:${this.port}`;
    this._debug(`connecting to ${url}${token ? ' (with saved token)' : ' (new handshake)'}`);

    this.status = {};
    this.connected = false;
    this._messageWaiters = [];
    this._stateWaiters = [];

    const ws = new this.WebSocketImpl(url);
    this.ws = ws;

    await new Promise((resolve, reject) => {
      let settled = false;
      const openTimeout = Math.max(1_000, connectTimeoutMs);
      const timer = setTimeout(() => {
        if (settled) return;
        settled = true;
        try { ws.close(); } catch {}
        reject(new Error(`Timed out connecting to Dorico at ${url}. Is Dorico running?`));
      }, openTimeout);

      ws.addEventListener('open', () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        resolve();
      });
      ws.addEventListener('error', () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        reject(new Error(`Could not connect to Dorico at ${url}. Is Dorico running?`));
      });
      ws.addEventListener('close', () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        reject(new Error(`Dorico closed the connection before opening (${url}).`));
      });
    });

    ws.addEventListener('message', (ev) => this._handleMessage(ev.data));
    ws.addEventListener('close', (ev) => this._handleClose(ev));
    ws.addEventListener('error', () => { /* handled via close */ });

    const connectMsg = {
      message: 'connect',
      clientName: this.clientName,
      handshakeVersion: HANDSHAKE_VERSION,
    };
    if (token) connectMsg.sessionToken = token;

    const firstP = this.waitForMessage(
      (m) => m.message === 'sessiontoken' || m.message === 'response',
      { label: token ? 'kConnected' : 'Dorico approval / sessiontoken', timeoutMs }
    );
    this._sendRaw(connectMsg);

    let first;
    try {
      first = await firstP;
    } catch (err) {
      try { ws.close(); } catch {}
      if (token && err.socketClosed) {
        const rejected = new Error('Saved Dorico session token was rejected.');
        rejected.tokenRejected = true;
        throw rejected;
      }
      if (token) {
        throw new Error(
          `${err.message} If Dorico forgot this client, remove "${this.tokenPath}" and re-run to approve again.`
        );
      }
      throw err;
    }

    if (first.message === 'sessiontoken') {
      const issued = first.sessionToken;
      if (!issued || typeof issued !== 'string') {
        throw new Error('Dorico returned an empty sessionToken.');
      }
      const connectedP = this.waitForMessage(
        (m) => m.message === 'response',
        { label: 'kConnected after acceptsessiontoken', timeoutMs: 10_000 }
      );
      this._sendRaw({ message: 'acceptsessiontoken', sessionToken: issued });
      const resp = await connectedP;
      if (resp.code !== 'kConnected') {
        throw new Error(`Dorico handshake failed: ${JSON.stringify(resp)}`);
      }
      saveToken(this.tokenPath, this.clientName, issued);
      this._debug(`saved session token to ${this.tokenPath}`);
    } else if (first.code !== 'kConnected') {
      const err = new Error(`Dorico rejected connect: ${JSON.stringify(first)}`);
      if (token) err.tokenRejected = true;
      throw err;
    }

    this.connected = true;
    await this.getStatus();
  }

  _sendRaw(obj) {
    if (!this.ws) throw new Error('Dorico WebSocket is not open.');
    const json = JSON.stringify(obj);
    this._debug(`>> ${json}`);
    this.ws.send(json);
  }

  _handleMessage(raw) {
    let msg;
    try {
      msg = JSON.parse(typeof raw === 'string' ? raw : String(raw));
    } catch {
      this._debug(`<< (non-JSON) ${raw}`);
      return;
    }

    if (msg.message === 'status') {
      Object.assign(this.status, msg);
      this._debug(`<< status id=${this.status.activeOpenScoreID} hasScore=${this.status.hasScore} act=${this.status.activatedForPlayback} play=${this.status.inPlayback}`);
    } else {
      this._debug(`<< ${JSON.stringify(msg)}`);
    }

    for (let i = 0; i < this._messageWaiters.length; i++) {
      const waiter = this._messageWaiters[i];
      if (waiter.pred(msg)) {
        this._messageWaiters.splice(i, 1);
        waiter.resolve(msg);
        break;
      }
    }

    if (msg.message === 'status') {
      for (let i = this._stateWaiters.length - 1; i >= 0; i--) {
        const waiter = this._stateWaiters[i];
        if (waiter.pred(this.status)) {
          this._stateWaiters.splice(i, 1);
          waiter.resolve({ ...this.status });
        }
      }
    }
  }

  _handleClose(ev) {
    this.connected = false;
    const err = new Error(`Dorico WebSocket closed (code ${ev?.code ?? 'unknown'}).`);
    err.socketClosed = true;
    const msgWaiters = this._messageWaiters.splice(0);
    const stateWaiters = this._stateWaiters.splice(0);
    for (const w of msgWaiters) w.reject(err);
    for (const w of stateWaiters) w.reject(err);
  }

  waitForMessage(pred, { label = 'message', timeoutMs = 15_000 } = {}) {
    return new Promise((resolve, reject) => {
      const entry = {
        pred,
        resolve: (value) => { clearTimeout(timer); resolve(value); },
        reject: (err) => { clearTimeout(timer); reject(err); },
      };
      const timer = setTimeout(() => {
        const idx = this._messageWaiters.indexOf(entry);
        if (idx >= 0) this._messageWaiters.splice(idx, 1);
        reject(new Error(`Timed out after ${timeoutMs} ms waiting for ${label}.`));
      }, timeoutMs);
      this._messageWaiters.push(entry);
    });
  }

  waitForState(pred, { label = 'Dorico state', timeoutMs = 30_000 } = {}) {
    if (pred(this.status)) {
      return Promise.resolve({ ...this.status });
    }
    return new Promise((resolve, reject) => {
      const entry = {
        pred,
        resolve: (value) => { clearTimeout(timer); resolve(value); },
        reject: (err) => { clearTimeout(timer); reject(err); },
      };
      const timer = setTimeout(() => {
        const idx = this._stateWaiters.indexOf(entry);
        if (idx >= 0) this._stateWaiters.splice(idx, 1);
        reject(new Error(`Timed out after ${timeoutMs} ms waiting for ${label}.`));
      }, timeoutMs);
      this._stateWaiters.push(entry);
    });
  }

  _enqueue(fn) {
    const run = this._requestQueue.then(fn, fn);
    this._requestQueue = run.catch(() => {});
    return run;
  }

  request(payload, expectedType, { timeoutMs = 15_000 } = {}) {
    return this._enqueue(async () => {
      const expected = new Set(Array.isArray(expectedType) ? expectedType : [expectedType]);
      expected.add('response');
      const waiter = this.waitForMessage(
        (m) => expected.has(m.message),
        { label: `response to ${payload.message}`, timeoutMs }
      );
      this._sendRaw(payload);
      const reply = await waiter;
      if (reply.message === 'response' && reply.code === 'kError') {
        throw new Error(`Dorico rejected ${payload.message}: ${reply.detail || 'kError'}`);
      }
      return reply;
    });
  }

  sendCommand(command, { timeoutMs = 20_000 } = {}) {
    return this._enqueue(async () => {
      const waiter = this.waitForMessage(
        (m) => m.message === 'response',
        { label: `response to ${command}`, timeoutMs }
      );
      this._sendRaw({ message: 'command', command });
      const reply = await waiter;
      if (reply.code !== 'kOK') {
        throw new Error(`Dorico command failed (${command}): ${reply.code}${reply.detail ? ` (${reply.detail})` : ''}`);
      }
      return reply;
    });
  }

  async getVersion() {
    return await this.request({ message: 'getappinfo', info: 'version' }, 'version');
  }

  async getStatus() {
    await this.request({ message: 'getstatus' }, 'status');
    return { ...this.status };
  }

  async getFlows() {
    return await this.request({ message: 'getflows' }, 'flowslist');
  }

  async getLayouts() {
    return await this.request({ message: 'getlayouts' }, 'layoutslist');
  }

  async openScore(filePath, { timeoutMs = 45_000 } = {}) {
    if (/[&?=]/.test(filePath)) {
      throw new Error(
        `Score path contains characters (&, ?, or =) that Dorico's File.Open command parser cannot accept: ${filePath}`
      );
    }
    const before = await this.getStatus();
    const prevId = before.hasScore ? before.activeOpenScoreID : null;
    if (!before.hasScore) {
      delete this.status.activeOpenScoreID;
      delete this.status.activatedForPlayback;
    }

    const openedP = this.waitForState(
      (s) => Boolean(s.hasScore) && s.activeOpenScoreID !== undefined && s.activeOpenScoreID !== prevId,
      { label: `score open (${path.basename(filePath)})`, timeoutMs }
    );
    await this.sendCommand(`File.Open?File=${filePath}`, { timeoutMs });
    let st;
    try {
      st = await openedP;
    } catch (err) {
      throw new Error(
        `${err.message} If Dorico is showing an "Activate Project for Playback" dialog, close other open scores first (or pass --close-existing).`
      );
    }

    st = await this.getStatus();
    if (!st.activatedForPlayback) {
      await this.waitForState(
        (s) => s.activeOpenScoreID === st.activeOpenScoreID && Boolean(s.activatedForPlayback),
        { label: `playback activation for score ${st.activeOpenScoreID}`, timeoutMs }
      );
      st = await this.getStatus();
    }
    return st;
  }

  async applyPlaybackTemplate(templateId, openScoreId) {
    const params = [`PlaybackTemplateID=${templateId}`];
    if (openScoreId !== undefined && openScoreId !== null) {
      params.push(`OpenScoreID=${openScoreId}`);
    }
    await this.sendCommand(`Play.ApplyPlaybackTemplate?${params.join('&')}`, { timeoutMs: 30_000 });
  }

  async stopPlayback() {
    if (!this.connected) return;
    try {
      await this.sendCommand('Play.Stop', { timeoutMs: 5_000 });
    } catch {
      // Best-effort during cleanup.
    }
  }

  async playFromStart({ expectedLengthMs = 15_000, startTimeoutMs = 15_000 } = {}) {
    await this.sendCommand('Play.SetPlayheadToFlowStart');
    if (this.status.inPlayback) {
      const stoppedP = this.waitForState((s) => !s.inPlayback, { label: 'playback stop before start', timeoutMs: 5_000 });
      await this.sendCommand('Play.Stop');
      await stoppedP;
    }

    const startedP = this.waitForState((s) => Boolean(s.inPlayback), {
      label: 'inPlayback=true',
      timeoutMs: startTimeoutMs,
    });
    await this.sendCommand('Play.StartOrStop?PlayFromLocation=kPlayhead');
    await startedP;

    const startTime = Date.now();
    const playTimeoutMs = Math.max(25_000, Math.ceil(expectedLengthMs * 2) + 15_000);
    await this.waitForState((s) => !s.inPlayback, {
      label: 'inPlayback=false (end of playback)',
      timeoutMs: playTimeoutMs,
    });
    return Date.now() - startTime;
  }

  async closeProject(openScoreId, { save = false, timeoutMs = 20_000 } = {}) {
    const closedP = this.waitForState(
      (s) => !s.hasScore || s.activeOpenScoreID !== openScoreId,
      { label: `close project ${openScoreId}`, timeoutMs }
    );
    await this.sendCommand(`File.CloseProject?OpenScoreID=${openScoreId}&Save=${save ? 'true' : 'false'}`, { timeoutMs });
    await closedP;
    if (!this.status.hasScore) {
      delete this.status.activeOpenScoreID;
      delete this.status.activatedForPlayback;
    }
  }

  async disconnect() {
    if (!this.ws) return;
    const ws = this.ws;
    this.ws = null;
    if (this.connected) {
      try { this._sendRaw({ message: 'disconnect' }); } catch {}
    }
    this.connected = false;
    try { ws.close(); } catch {}
  }
}

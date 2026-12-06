// The API a service plugin is given (OSC WP3), seen from inside a real server
// through the test plugin, which records its frames and runs API calls that
// this suite hands it (see server/src/plugins/test_service.cpp):
//   * its frames are the ones a WebSocket client gets: the same sequence,
//     frame for frame, through a scripted cue run, after a playback_snapshot;
//   * its commands run as a socket's do, and the ones that set something
//     about one connection are refused;
//   * secrets reach it masked as for an API token, with the login off as well
//     as on;
//   * with the login on it acts as an in-memory API token named "OSC": the
//     show's routes answer it, the Server tier and the filesystem refuse it,
//     /api/tokens doesn't list it, users.json doesn't hold it, and nobody can
//     revoke it; a client's own token, named per call, is honoured and
//     revocation takes effect at once;
//   * its credential never appears in the log, and its session closes before
//     the control server stops.
//
// It needs a server built with the test plugin:
//   cmake -S server -B server/build-svc -DLIVEPLAY_TEST_SERVICE_PLUGIN=ON ...
//
// usage: node osc-apiclient-e2e.js <port> <testPluginServerExe>
//        (never 4480: that may be the live app)
const fs   = require('fs');
const os   = require('os');
const path = require('path');
const { spawn, execFile } = require('child_process');

const PORT = process.argv[2];
if (!PORT || PORT === '4480' || !process.argv[3]) {
  console.error('usage: node osc-apiclient-e2e.js <port other than 4480> <testPluginServerExe>');
  process.exit(2);
}
// Resolved, because `start` on Windows reads a forward slash as a switch.
const EXE  = path.resolve(process.argv[3]);
const BASE = `http://127.0.0.1:${PORT}`;
const MASK = '••••••';

let failures = 0;
const ok = (name, pass, detail = '') => {
  console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}   ${detail}`);
  if (!pass) failures++;
};
const sleep = ms => new Promise(r => setTimeout(r, ms));
const short = (v, n = 160) => { const s = typeof v === 'string' ? v : JSON.stringify(v); return s && s.length > n ? s.slice(0, n) + '…' : s; };

// ---- The server ---------------------------------------------------------------

// Launched the way the app launches it. On Windows that means a console window
// of its own, because closing that window is what a clean stop goes through.
async function startServer(dataDir, logFile, env) {
  const pidFile = path.join(dataDir, 'pid.json');
  const args = ['--port', PORT, '--bind', '127.0.0.1', '--data-dir', dataDir, '--pidfile', pidFile];
  const opts = { detached: true, env: { ...process.env, ...env } };
  if (process.platform === 'win32') {
    spawn('cmd.exe', ['/c', 'start', '', '/D', path.dirname(EXE), EXE, ...args],
          { ...opts, stdio: 'ignore', windowsHide: false }).unref();
  } else {
    const log = fs.openSync(logFile, 'a');
    spawn(EXE, args, { ...opts, stdio: ['ignore', log, log] }).unref();
  }
  for (let i = 0; i < 100; i++) {
    try { return JSON.parse(fs.readFileSync(pidFile, 'utf8')).pid; } catch { await sleep(100); }
  }
  throw new Error('the server never wrote its pidfile');
}
const isAlive = (pid) => { try { process.kill(pid, 0); return true; } catch { return false; } };
const logsText = (dataDir, logFile) => {
  const files = [logFile];
  const dir = path.join(dataDir, 'logs');
  if (fs.existsSync(dir)) files.push(...fs.readdirSync(dir).map(f => path.join(dir, f)));
  return files.filter(f => fs.existsSync(f)).map(f => fs.readFileSync(f, 'utf8')).join('\n');
};
// A clean stop. On Windows, node's kill() is a hard terminate and taskkill can't
// politely close a console process, so this joins the server's console and
// sends the Ctrl+Break its handler shuts down on.
const askToQuit = (pid) => new Promise((resolve) => {
  if (process.platform !== 'win32') {
    try { process.kill(pid, 'SIGTERM'); } catch { /* gone */ }
    resolve();
    return;
  }
  const script = `
    Add-Type -Namespace LivePlayTest -Name Console -MemberDefinition '
      [DllImport("kernel32.dll")] public static extern bool FreeConsole();
      [DllImport("kernel32.dll")] public static extern bool AttachConsole(uint id);
      [DllImport("kernel32.dll")] public static extern bool SetConsoleCtrlHandler(IntPtr h, bool add);
      [DllImport("kernel32.dll")] public static extern bool GenerateConsoleCtrlEvent(uint ev, uint group);
    '
    [LivePlayTest.Console]::FreeConsole() | Out-Null
    if (-not [LivePlayTest.Console]::AttachConsole(${Number(pid)})) { exit 1 }
    [LivePlayTest.Console]::SetConsoleCtrlHandler([IntPtr]::Zero, $true) | Out-Null
    [LivePlayTest.Console]::GenerateConsoleCtrlEvent(1, 0) | Out-Null
  `;
  execFile('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', script],
           { windowsHide: true }, () => resolve());
});
const crashLogs = (dirs) => dirs.flatMap((d) => {
  const logs = path.join(d, 'crash-logs');
  return fs.existsSync(logs) ? fs.readdirSync(logs).map(f => path.join(logs, f)) : [];
});
const inOrder = (log, texts) => {
  const at = texts.map(t => log.indexOf(t));
  return at.every((p, i) => p >= 0 && (i === 0 || p > at[i - 1]));
};

// REST as a client on the LAN would call it.
let session = null;
async function rest(p, { method = 'GET', body, as } = {}) {
  const headers = { 'content-type': 'application/json' };
  const t = as === undefined ? session : as;
  if (t) headers.Authorization = `Bearer ${t}`;
  const r = await fetch(BASE + p, { method, headers, body: body === undefined ? undefined : JSON.stringify(body) });
  const text = await r.text();
  let parsed; try { parsed = JSON.parse(text); } catch { parsed = text; }
  return { status: r.status, body: parsed, text };
}

function writeWav(file, seconds) {
  const rate = 48000, ch = 2, n = Math.floor(rate * seconds);
  const data = Buffer.alloc(n * ch * 2);
  const h = Buffer.alloc(44);
  h.write('RIFF', 0); h.writeUInt32LE(36 + data.length, 4); h.write('WAVE', 8);
  h.write('fmt ', 12); h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(ch, 22);
  h.writeUInt32LE(rate, 24); h.writeUInt32LE(rate * ch * 2, 28); h.writeUInt16LE(ch * 2, 32);
  h.writeUInt16LE(16, 34); h.write('data', 36); h.writeUInt32LE(data.length, 40);
  fs.writeFileSync(file, Buffer.concat([h, data]));
}

// A WebSocket client, keeping every text frame in order.
function socket(token) {
  const frames = [];
  const ws = new WebSocket(`ws://127.0.0.1:${PORT}/ws${token ? `?access_token=${encodeURIComponent(token)}` : ''}`);
  ws.addEventListener('message', (e) => { if (typeof e.data === 'string') frames.push(e.data); });
  const opened = new Promise((res, rej) => {
    ws.addEventListener('open', res);
    ws.addEventListener('error', () => rej(new Error('the socket did not open')));
  });
  return { ws, frames, opened, send: (m) => ws.send(JSON.stringify(m)), close: () => ws.close() };
}

// ---- The test plugin, driven through its folder ---------------------------------

let pluginDir = null;
let seq = 0;
async function viaPlugin(call, waitMs = 6000) {
  const name = `${String(++seq).padStart(4, '0')}.json`;
  const part = path.join(pluginDir, 'requests', name + '.part');
  fs.writeFileSync(part, JSON.stringify(call));
  fs.renameSync(part, path.join(pluginDir, 'requests', name));
  const out = path.join(pluginDir, 'responses', name);
  for (let i = 0; i < waitMs / 25; i++) {
    if (fs.existsSync(out)) return JSON.parse(fs.readFileSync(out, 'utf8'));
    await sleep(25);
  }
  throw new Error(`the test plugin never answered ${short(call, 80)}`);
}
const pluginRequest = (method, p, body, bearer) =>
  viaPlugin({ kind: 'request', method, path: p, ...(body === undefined ? {} : { body }), ...(bearer ? { bearer } : {}) });
const pluginCommand = (message, bearer) => viaPlugin({ kind: 'command', message, ...(bearer ? { bearer } : {}) });

// Every complete line so far (the last may still be being written).
const pluginFrames = () => {
  const f = path.join(pluginDir, 'frames.jsonl');
  if (!fs.existsSync(f)) return [];
  const lines = fs.readFileSync(f, 'utf8').split('\n');
  lines.pop();
  return lines;
};
const kindOf = (frame) => {
  try { const m = JSON.parse(frame); return m.op ? `${m.type}:${m.op}` : m.type; } catch { return '?'; }
};
const waitFor = async (get, pred, ms = 3000) => {
  for (let i = 0; i < ms / 25; i++) { const v = get(); if (pred(v)) return v; await sleep(25); }
  return get();
};
// From the frame that mentions `a` to the one that mentions `b`, both included.
const between = (frames, a, b) => {
  const i = frames.findIndex(f => f.includes(a));
  const j = frames.findIndex(f => f.includes(b));
  return i < 0 || j < i ? null : frames.slice(i, j + 1);
};
const tally = (frames) => {
  const t = {};
  for (const f of frames) t[kindOf(f)] = (t[kindOf(f)] || 0) + 1;
  return t;
};

(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-apiclient-'));
  const dataDir = path.join(root, 'data');
  pluginDir = path.join(root, 'plugin');
  const showDir = path.join(root, 'show');
  for (const d of [dataDir, pluginDir, showDir]) fs.mkdirSync(d);
  const logFile = path.join(root, 'server.log');
  const wav = path.join(showDir, 'tone.wav');
  writeWav(wav, 0.6);
  const before = crashLogs([dataDir, path.dirname(EXE)]);
  const sockets = [];
  let pid = 0;

  try {
    pid = await startServer(dataDir, logFile, { LIVEPLAY_TEST_SERVICE: '', LIVEPLAY_TEST_SERVICE_DIR: pluginDir });
    let up = false;
    for (let i = 0; i < 100 && !up; i++) { up = (await rest('/api/health')).status === 200; if (!up) await sleep(100); }
    ok('the server answers', up);

    // ---- The virtual session's first frames -------------------------------------
    {
      const frames = await waitFor(pluginFrames, fs_ => fs_.some(f => kindOf(f) === 'playback_snapshot'));
      const first = frames.findIndex(f => kindOf(f) !== 'meters');
      ok('the plugin is sent a playback_snapshot on subscribing, before any other frame but meters',
         first >= 0 && kindOf(frames[first]) === 'playback_snapshot',
         first >= 0 ? `first: ${kindOf(frames[first])} at ${first}` : 'none');
    }

    // ---- A show to run ---------------------------------------------------------------
    const cue = (uuid, name) => ({
      uuid, type: 'audio', displayName: name, mediaServerPath: wav.replace(/\\/g, '/'),
      endBehavior: { action: 'nothing' }, duckingBehavior: { mode: 'no-ducking' },
    });
    let r = await rest('/api/project/document', { method: 'PUT', body: {
      name: 'apiclient', version: '2.6.0', busSchema: 2, folderPath: showDir.replace(/\\/g, '/'),
      eventConnections: [{ id: 'h1', name: 'Device', plugin: 'http', enabled: true,
                           config: { baseUrl: 'http://127.0.0.1:9', headers: '', timeoutMs: 500 } }],
      items: [cue('cue-1', 'One'), cue('cue-2', 'Two'), cue('cue-3', 'Three')],
    } });
    ok('a show is accepted', r.status === 200, `HTTP ${r.status}`);
    await sleep(800);

    // ---- The same frames as a socket, through a scripted cue run --------------------
    const anon = socket();
    sockets.push(anon);
    await anon.opened;
    await waitFor(() => anon.frames, f => f.some(x => kindOf(x) === 'playback_snapshot'));
    const tag = Date.now().toString(36);
    const markA = `marker-A-${tag}`, markB = `marker-B-${tag}`;
    await rest('/api/project/items/cue-3', { method: 'PATCH', body: { displayName: markA } });
    await rest('/api/project/items/cue-1/play', { method: 'POST', body: {} });
    await sleep(300);
    const armed = await pluginCommand({ type: 'set_next_item', item_uuid: 'cue-2' });
    ok('a command from the plugin runs (set_next_item)', armed.status === 200, short(armed));
    await sleep(100);
    r = await rest('/api/transport/go', { method: 'POST', body: {} });
    ok('GO plays what the plugin armed', r.status === 200, `HTTP ${r.status} ${short(r.body)}`);
    await sleep(300);
    anon.send({ type: 'stop', item_uuid: 'cue-1' });
    await sleep(200);
    await rest('/api/transport/stop_all', { method: 'POST', body: { fade_ms: 0 } });
    await sleep(300);
    await rest('/api/project/items/cue-1/play', { method: 'POST', body: {} });
    await sleep(1000);   // it ends by itself
    await rest('/api/project/items/cue-3', { method: 'PATCH', body: { displayName: markB } });

    const wsRun = await waitFor(() => between(anon.frames, markA, markB), Boolean);
    const plRun = await waitFor(() => between(pluginFrames(), markA, markB), Boolean);
    if (!wsRun || !plRun) {
      ok('both saw the whole run', false, `socket: ${!!wsRun}, plugin: ${!!plRun}`);
    } else {
      const counts = tally(plRun);
      ok('the run produced cue_state, next_item_set and meters frames',
         (counts.cue_state || 0) >= 4 && counts['doc_patch:next_item_set'] >= 1 && (counts.meters || 0) >= 30,
         JSON.stringify(counts));
      let diff = -1;
      for (let i = 0; i < Math.max(wsRun.length, plRun.length); i++) {
        if (wsRun[i] !== plRun[i]) { diff = i; break; }
      }
      ok('the plugin got the same frames as the socket, in the same order',
         diff < 0, diff < 0 ? `${plRun.length} frames`
           : `first difference at ${diff} of ${wsRun.length}/${plRun.length}: socket ${short(wsRun[diff], 90)} | plugin ${short(plRun[diff], 90)}`);
    }

    // ---- Commands --------------------------------------------------------------------
    r = await pluginCommand({ type: 'ping' });
    ok('a ping answers what a socket gets', r.status === 200 && r.body?.type === 'pong', short(r));
    r = await pluginCommand({ type: 'set_meter_hz', hz: 5 });
    ok('a command about one connection is refused', r.status === 400 && /connection/.test(r.body?.message || ''), short(r));
    r = await pluginCommand({ type: 'no_such_command' });
    ok('an unknown command is refused as a socket is told', r.status === 400 && r.body?.message === 'unknown type', short(r));
    r = await pluginRequest('GET', '/api/state/summary');
    ok('a REST read answers', r.status === 200 && r.body?.project !== undefined, `HTTP ${r.status}`);
    r = await pluginRequest('GET', '/api/state summary');
    ok('a path that can\'t be sent is refused before sending', r.status === 0 && /path/.test(r.error), short(r));
    {
      // A call's own time limit (OSC WP6): the waveform of five minutes of
      // audio takes longer than 1 ms to read, and well under the default 2 s.
      const long = path.join(showDir, 'long.wav');
      writeWav(long, 300);
      const wf = `/api/waveform_path?path=${encodeURIComponent(long.replace(/\\/g, '/'))}&buckets=100`;
      r = await viaPlugin({ kind: 'request', method: 'GET', path: wf, timeoutMs: 1 });
      ok('a call given 1 ms gives up, and says what the limit was', r.status === 0 && /the limit was 1 ms/.test(r.error || ''),
         short(r));
      r = await viaPlugin({ kind: 'request', method: 'GET', path: wf });
      ok('...the same call, with the default limit, answers', r.status === 200, `HTTP ${r.status} ${short(r.error)}`);
      r = await pluginRequest('GET', '/api/state/summary');
      ok('...and the connection that gave up isn\'t used again', r.status === 200, `HTTP ${r.status} ${short(r.error)}`);
    }
    r = await viaPlugin({ kind: 'auth_required' });
    ok('with no accounts, no login is required', r.value === false, short(r));

    // ---- Secrets, with the login off -------------------------------------------------
    {
      const mark = anon.frames.length, pmark = pluginFrames().length;
      await rest('/api/project/items/cue-3', { method: 'PATCH', body: { events: [{
        id: 'ev-1', trigger: 'start', plugin: 'http', action: 'request', connectionId: 'h1',
        options: { method: 'GET', path: '/x', headers: 'X-Api-Key: k123\nAccept: text/plain', contentType: 'none' } }] } });
      await rest('/api/events/connections', { method: 'PUT', body: { connections: [{
        id: 'h1', name: 'Device', plugin: 'http', enabled: true,
        config: { baseUrl: 'http://127.0.0.1:9', headers: 'Authorization: Bearer good\nAccept: text/plain', timeoutMs: 500 } }] } });
      const find = (frames, op) => frames.find(f => kindOf(f) === `doc_patch:${op}`);
      const pl = await waitFor(() => pluginFrames().slice(pmark),
                               f => find(f, 'item_updated') && find(f, 'event_connections_changed'));
      const ws = await waitFor(() => anon.frames.slice(mark),
                               f => find(f, 'item_updated') && find(f, 'event_connections_changed'));
      const pItem = find(pl, 'item_updated') || '', pConn = find(pl, 'event_connections_changed') || '';
      const wItem = find(ws, 'item_updated') || '';
      ok('the socket (login off) is sent an item patch with the key hidden, the rest as typed',
         wItem.includes(`X-Api-Key: ${MASK}`) && wItem.includes('Accept: text/plain') && !wItem.includes('k123'),
         short(wItem.slice(wItem.indexOf('headers')), 90));
      ok("the plugin's item patch hides every header value, as an API token's does",
         pItem.includes(`X-Api-Key: ${MASK}`) && pItem.includes(`Accept: ${MASK}`) &&
         !pItem.includes('k123') && !pItem.includes('text/plain'),
         short(pItem.slice(pItem.indexOf('headers')), 90));
      ok("...and so does its event_connections_changed",
         pConn.includes(`Accept: ${MASK}`) && !pConn.includes('Bearer good') && !pConn.includes('text/plain'),
         short(pConn.slice(pConn.indexOf('headers')), 90));
    }

    // ---- The login on ------------------------------------------------------------------
    const password = 'apiclient-pass-1';
    r = await rest('/api/users', { method: 'POST', body: { name: 'apiadmin', password, role: 'admin' } });
    ok('an administrator is created (the login is on)', r.status === 200 || r.status === 201, `HTTP ${r.status}`);
    r = await rest('/api/auth/login', { method: 'POST', body: { name: 'apiadmin', password } });
    session = r.body?.token;
    r = await rest('/api/tokens', { method: 'POST', body: { name: 'osc-e2e', password } });
    const apiToken = r.body?.token, apiTokenId = r.body?.id;
    ok('an API token is issued', !!apiToken, `HTTP ${r.status}`);

    r = await viaPlugin({ kind: 'auth_required' });
    ok('the plugin is told a login is required', r.value === true, short(r));
    r = await pluginRequest('GET', '/api/auth/me');
    const me = r.body?.user || {};
    ok("the plugin's requests run as an API token named OSC",
       r.status === 200 && me.kind === 'token' && me.name === 'OSC' && me.role === 'operator', short(r.body));
    const serviceId = me.id || '';
    r = await pluginRequest('GET', '/api/state/summary');
    ok('...which the show answers', r.status === 200, `HTTP ${r.status}`);
    r = await pluginCommand({ type: 'ping' });
    ok('...and its commands run', r.status === 200 && r.body?.type === 'pong', short(r));
    for (const [method, p, why] of [
      ['GET', `/api/fs/list?path=${encodeURIComponent(showDir.replace(/\\/g, '/'))}`, 'the filesystem'],
      ['GET', '/api/users', 'the accounts'],
      ['GET', '/api/tokens', 'the token list'],
      ['GET', '/api/server/config', "the server's configuration"],
      ['GET', '/api/clients', 'who is connected'],
    ]) {
      r = await pluginRequest(method, p);
      ok(`...but ${why} refuses it`, r.status === 403, `${method} ${p.split('?')[0]}: HTTP ${r.status}`);
    }
    r = await pluginRequest('PUT', '/api/events/connections', { connections: [] });
    ok("...and it can't change event connections", r.status === 403, `HTTP ${r.status}`);

    r = await rest('/api/tokens');
    const names = Array.isArray(r.body) ? r.body.map(t => t.name) : (r.body?.tokens || []).map(t => t.name);
    ok('/api/tokens lists the issued token and not the service principal',
       names.includes('osc-e2e') && !names.includes('OSC'), JSON.stringify(names));
    const stored = fs.readFileSync(path.join(dataDir, 'users.json'), 'utf8');
    ok('users.json holds no trace of it', !!serviceId && !stored.includes(serviceId) && !stored.includes('service-') &&
       !stored.includes('"OSC"'), serviceId);
    r = await rest(`/api/tokens/${encodeURIComponent(serviceId)}`, { method: 'DELETE' });
    ok("an administrator can't revoke it", r.status === 404, `HTTP ${r.status}`);
    r = await pluginRequest('GET', '/api/state/summary');
    ok('...and it still works', r.status === 200, `HTTP ${r.status}`);

    // ---- A client's own token, per call -----------------------------------------------------
    r = await pluginRequest('GET', '/api/auth/me', undefined, apiToken);
    ok("a call naming a client's token runs as that token", r.status === 200 && r.body?.user?.name === 'osc-e2e',
       short(r.body));
    r = await viaPlugin({ kind: 'token_is_api', bearer: apiToken });
    ok('token_is_api: an API token is one', r.value === true, short(r));
    r = await viaPlugin({ kind: 'token_is_api', bearer: session });
    ok("token_is_api: a person's session token isn't", r.value === false, short(r));
    r = await viaPlugin({ kind: 'token_is_api', bearer: 'lpk1_nothing_AAAA' });
    ok('token_is_api: an invalid token is neither', r.value === null, short(r));
    r = await pluginRequest('GET', '/api/state/summary', undefined, 'lpk1_nothing_AAAA');
    ok('a request with an invalid token is refused', r.status === 401, `HTTP ${r.status}`);
    r = await pluginCommand({ type: 'ping' }, 'lpk1_nothing_AAAA');
    ok('...and so is a command', r.status === 401, short(r));
    r = await pluginCommand({ type: 'ping' }, apiToken);
    ok("a command with the client's token runs", r.status === 200, short(r));

    // ---- Frames with the login on, beside an API token's socket ------------------------------
    {
      const tok = socket(apiToken);
      sockets.push(tok);
      await tok.opened;
      await waitFor(() => tok.frames, f => f.some(x => kindOf(x) === 'playback_snapshot'));
      const pmark = pluginFrames().length;
      const markC = `marker-C-${tag}`;
      await rest('/api/project/items/cue-3', { method: 'PATCH', body: { displayName: markC, events: [{
        id: 'ev-1', trigger: 'start', plugin: 'http', action: 'request', connectionId: 'h1',
        options: { method: 'GET', path: '/y', headers: 'X-Api-Key: k456\nAccept: text/plain', contentType: 'none' } }] } });
      const pl = (await waitFor(() => pluginFrames().slice(pmark), f => f.some(x => x.includes(markC)))).find(x => x.includes(markC));
      const ws = (await waitFor(() => tok.frames, f => f.some(x => x.includes(markC)))).find(x => x.includes(markC));
      ok('with the login on, the plugin still gets frames', !!pl);
      ok("...masked exactly as an API token's socket gets them", !!pl && pl === ws && !pl.includes('k456') &&
         !pl.includes('text/plain'), short(pl && pl.slice(pl.indexOf('headers')), 90));
    }

    // ---- Revocation, at once -------------------------------------------------------------------
    r = await rest(`/api/tokens/${encodeURIComponent(apiTokenId)}`, { method: 'DELETE' });
    ok('the client token is revoked', r.status === 200, `HTTP ${r.status}`);
    r = await pluginRequest('GET', '/api/state/summary', undefined, apiToken);
    ok('...and a request naming it is refused at once', r.status === 401, `HTTP ${r.status}`);
    r = await pluginCommand({ type: 'ping' }, apiToken);
    ok('...and so is a command', r.status === 401, short(r));
    r = await pluginRequest('GET', '/api/state/summary');
    ok("the plugin's own credential still works", r.status === 200, `HTTP ${r.status}`);

    // ---- Stopping ---------------------------------------------------------------------------------
    for (const s of sockets) s.close();
    const asked = Date.now();
    await askToQuit(pid);
    for (let i = 0; i < 150 && isAlive(pid); i++) await sleep(100);
    ok('the server quits', !isAlive(pid), `${Date.now() - asked} ms`);
    const log = logsText(dataDir, logFile);
    ok('the shutdown ran to the end', log.includes('Bye.'));
    const fresh = crashLogs([dataDir, path.dirname(EXE)]).filter(f => !before.includes(f));
    ok('no crash log was written', fresh.length === 0, fresh.join(', '));
    ok('the virtual session opened once the control server was listening',
       inOrder(log, ['Control server listening on', 'Virtual session #', 'opened for OSC', "Service plugin 'test' started."]));
    ok('...and closed before the plugin was stopped, and that before the control server',
       inOrder(log, ['(OSC) closed', "Service plugin 'test' stopped.", 'Control server stopped.', 'Bye.']));
    ok("the plugin's commands are logged under its name", log.includes('Client (OSC) -> Server'));
    ok('its credential never appears in the log', !!serviceId && !log.includes(`lpk1_${serviceId}_`), serviceId);
    // But one: the call given 1 ms hung up, so Crow couldn't write its answer.
    const errors = log.split(/\r?\n/).filter(l => l.includes('[ERROR]'));
    const unasked = errors.filter(l => !/\[Crow\] asio\.system:\d+ - buffer write error/.test(l));
    ok('no error was logged but Crow\'s, for the call that gave up', unasked.length === 0 && errors.length <= 1,
       (unasked[0] || errors.join(' | ')).slice(0, 160));
  } catch (e) {
    ok('ran to the end', false, e?.stack ?? String(e));
  } finally {
    for (const s of sockets) { try { s.close(); } catch { /* closed */ } }
    if (pid && isAlive(pid)) { try { process.kill(pid); } catch { /* gone */ } }
    await sleep(300);
    if (failures) console.log(`server files kept in ${root}`);
    else { try { fs.rmSync(root, { recursive: true, force: true }); } catch { /* in use */ } }
  }
  console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
  process.exit(failures ? 1 : 0);
})();

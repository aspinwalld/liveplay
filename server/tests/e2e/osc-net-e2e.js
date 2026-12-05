// The OSC interface's network layer (OSC WP5) in a real server:
//   * off by default: no OSC socket at all, checked by binding the port;
//   * turned on in the settings, it listens on UDP and TCP at once, on the
//     server's own address unless told another, IPv6 included;
//   * /liveplay/ping, /version, /connect, /disconnect and /replyPort; every
//     OSC 1.1 argument type comes back from a ping as it went; bundles run in
//     order;
//   * TCP takes SLIP and a length prefix on the same port, telling them apart
//     from the first byte, and answers in the client's framing; anything else
//     is closed;
//   * the allow-list: a source it doesn't admit is never answered, not even
//     with an error; "read" clients; a new list closes what it no longer
//     admits;
//   * the lease: a UDP client is forgotten leaseSeconds after its last
//     packet; a TCP client lasts as long as its connection;
//   * maxClients, the error budget (20 a second), an answer too big for UDP;
//   * settings applied live: a new port or address rebinds (TCP clients
//     closed, UDP clients kept); a save that changes nothing closes nothing; a
//     port that's taken is reported and taken once it is free;
//   * with the login on, /liveplay/connect takes an API token and nothing
//     else, a revoked token stops working at once, and no token is logged;
//   * the sockets close before the control server stops.
//
// usage: node osc-net-e2e.js <port> <serverExe>
//        (never 4480: that may be the live app). OSC uses <port>+10 to +12,
//        on 127.0.0.1 and ::1 only.
'use strict';
const fs    = require('fs');
const os    = require('os');
const path  = require('path');
const dgram = require('dgram');
const net   = require('net');
const { spawn, execFile } = require('child_process');
const OSC   = require('./lib/osc');

const PORT = process.argv[2];
if (!PORT || PORT === '4480' || !process.argv[3]) {
  console.error('usage: node osc-net-e2e.js <port other than 4480> <serverExe>');
  process.exit(2);
}
const EXE  = path.resolve(process.argv[3]);   // resolved: `start` on Windows reads a forward slash as a switch
const BASE = `http://127.0.0.1:${PORT}`;
const OSC1 = Number(PORT) + 10, OSC2 = Number(PORT) + 11, OSC3 = Number(PORT) + 12;

let failures = 0;
const ok = (name, pass, detail = '') => {
  console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}   ${detail}`);
  if (!pass) failures++;
};
const sleep = ms => new Promise(r => setTimeout(r, ms));
const short = (v, n = 200) => {
  const s = typeof v === 'string' ? v : JSON.stringify(v, (k, x) => typeof x === 'bigint' ? String(x) : x);
  return s && s.length > n ? s.slice(0, n) + '…' : s;
};
async function eventually(test, ms = 5000) {
  const until = Date.now() + ms;
  for (;;) {
    if (await test()) return true;
    if (Date.now() > until) return false;
    await sleep(50);
  }
}

// ---- The server ---------------------------------------------------------------

// Launched the way the app launches it. On Windows that means a console window
// of its own, because closing that window is what a clean stop goes through.
async function startServer(dataDir, logFile) {
  const pidFile = path.join(dataDir, 'pid.json');
  // --verbose: the plugin logs every message at debug level, and the token
  // check (section 16) reads that line too.
  const args = ['--port', PORT, '--bind', '127.0.0.1', '--data-dir', dataDir, '--pidfile', pidFile, '--verbose'];
  if (process.platform === 'win32') {
    spawn('cmd.exe', ['/c', 'start', '', '/D', path.dirname(EXE), EXE, ...args],
          { detached: true, stdio: 'ignore', windowsHide: false }).unref();
  } else {
    const log = fs.openSync(logFile, 'a');
    spawn(EXE, args, { detached: true, stdio: ['ignore', log, log] }).unref();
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
// The log line that carries this text, for a failure's detail.
const lineWith = (log, text) => log.split(/\r?\n/).find(l => l.includes(text)) || '(not logged)';
// A clean stop. On Windows, node's kill() is a hard terminate, so this joins
// the server's console and sends the Ctrl+Break its handler shuts down on.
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
const count = (log, text) => log.split(text).length - 1;

// REST as a client on the LAN would call it; `session` once the login is on.
let session = null;
async function rest(p, { method = 'GET', body, as } = {}) {
  const headers = { 'content-type': 'application/json' };
  const t = as === undefined ? session : as;
  if (t) headers.Authorization = `Bearer ${t}`;
  // A time limit, so a server that hangs fails a check rather than the run.
  const r = await fetch(BASE + p, { method, headers, body: body === undefined ? undefined : JSON.stringify(body),
                                   signal: AbortSignal.timeout(15000) });
  const text = await r.text();
  let parsed; try { parsed = JSON.parse(text); } catch { parsed = text; }
  return { status: r.status, body: parsed };
}
const patchOsc = (osc) => rest('/api/server/config', { method: 'PATCH', body: { osc } });
const oscStatus = async () => (await rest('/api/osc/status')).body || {};
const status = async () => (await oscStatus()).status || {};
const same = (a, b) => JSON.stringify(a) === JSON.stringify(b);

// ---- OSC clients ---------------------------------------------------------------

// Messages as they arrive, bundles opened; next() takes the oldest.
function inbox() {
  const items = [];
  return {
    items,
    push(buf) {
      try { items.push(...OSC.messages(OSC.decode(buf))); } catch { items.push({ address: '(not OSC)', args: [] }); }
    },
    async next(ms = 1500) {
      const until = Date.now() + ms;
      while (!items.length && Date.now() < until) await sleep(5);
      return items.shift() || null;
    },
    async collect(ms) { await sleep(ms); return items.splice(0); },
    drain() { items.splice(0); },
  };
}

const opened = [];   // closed at the end, whatever happened

async function udp(family = 'udp4', host = '127.0.0.1') {
  const sock = dgram.createSocket(family);
  const box = inbox();
  sock.on('message', (buf) => box.push(buf));
  sock.on('error', () => {});
  await new Promise((res) => sock.bind(0, host, res));
  const c = {
    ...box,
    port: sock.address().port,
    sendRaw(buf, port = OSC1, to = host) { sock.send(buf, port, to); },
    send(address, args = [], port = OSC1, to = host) { sock.send(OSC.message(address, args), port, to); },
    close() { try { sock.close(); } catch { /* closed */ } },
  };
  opened.push(c);
  return c;
}

// framing: 'slip', 'slip-noend' (END only after each packet), 'length' or 'raw'.
async function tcp(framing = 'slip', port = OSC1, host = '127.0.0.1') {
  const sock = net.connect(port, host);
  const box = inbox();
  const reader = framing === 'length' ? new OSC.LengthReader() : new OSC.SlipReader();
  let closed = false;
  sock.on('data', (chunk) => { for (const p of reader.feed(chunk)) box.push(p); });
  sock.on('close', () => { closed = true; });
  sock.on('error', () => {});
  await new Promise((res) => { sock.once('connect', res); sock.once('close', res); });
  const frame = (p) => framing === 'length' ? OSC.lengthFrame(p)
    : framing === 'slip-noend' ? OSC.slipFrame(p, { leadingEnd: false }) : OSC.slipFrame(p);
  const c = {
    ...box,
    get closed() { return closed; },
    get unreadable() { return reader.bad || null; },   // a length-prefix stream it couldn't follow
    port: sock.localPort,
    writeRaw(buf) { sock.write(buf); },
    sendPacket(p) { sock.write(frame(p)); },
    send(address, args = []) { sock.write(frame(OSC.message(address, args))); },
    waitClosed(ms = 2000) { return eventually(() => closed, ms); },
    end() { sock.end(); },
    close() { sock.destroy(); },
  };
  opened.push(c);
  return c;
}

// Whether this process can bind the port itself: if it can, the server isn't on it.
const udpBindable = (port, host = '127.0.0.1') => new Promise((res) => {
  const s = dgram.createSocket(host.includes(':') ? 'udp6' : 'udp4');
  s.on('error', () => { try { s.close(); } catch { /* */ } res(false); });
  s.bind(port, host, () => s.close(() => res(true)));
});
const tcpBindable = (port, host = '127.0.0.1') => new Promise((res) => {
  const s = net.createServer();
  s.on('error', () => res(false));
  s.listen({ port, host, exclusive: true }, () => s.close(() => res(true)));
});
// Holds a port, UDP and TCP, until released.
async function hold(port, host = '127.0.0.1') {
  const u = dgram.createSocket('udp4');
  await new Promise((res) => u.bind(port, host, res));
  const t = net.createServer();
  await new Promise((res) => t.listen({ port, host, exclusive: true }, res));
  return { release: () => Promise.all([new Promise(r => u.close(r)), new Promise(r => t.close(r))]) };
}

const reply = (m) => { try { return JSON.parse(m.args[0].value); } catch { return {}; } };
const sameArg = (a, b) => {
  if (!a || !b || a.type !== b.type) return false;
  if (b.value === undefined) return a.value === undefined;
  if (Buffer.isBuffer(b.value)) return Buffer.isBuffer(a.value) && a.value.equals(b.value);
  if (b.type === 'f') return a.value === Math.fround(b.value);
  return a.value === b.value;
};
const sameArgs = (a, b) => a.length === b.length && a.every((x, k) => sameArg(x, b[k]));
const S = (value) => ({ type: 's', value });
const clientAt = (st, port, host = '127.0.0.1') =>
  (st.clients || []).find(c => c.address === (host.includes(':') ? `[${host}]:${port}` : `${host}:${port}`));

(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-osc-net-'));
  const dataDir = path.join(root, 'data');
  fs.mkdirSync(dataDir);
  const logFile = path.join(root, 'server.log');
  const logs = () => logsText(dataDir, logFile);
  const crashBefore = crashLogs([dataDir, path.dirname(EXE)]);
  let pid = 0;
  try {
    pid = await startServer(dataDir, logFile);
    ok('the server answers', await eventually(async () => {
      try { return (await fetch(BASE + '/api/health', { signal: AbortSignal.timeout(5000) })).ok; } catch { return false; }
    }, 10000));

    // ---- 1. Off by default ----------------------------------------------------------
    let o = await oscStatus();
    let s = o.status || {};
    ok('on a fresh data directory OSC is off, and the plugin is running', o.state === 'running' &&
       o.enabled === false && s.udp?.listening === false && s.tcp?.listening === false &&
       s.udp?.address === null && same(s.clients, []), short(o));
    ok('...with no OSC socket open: its default port, 4482, binds here, UDP and TCP',
       await udpBindable(4482) && await tcpBindable(4482));
    ok('...nor this suite\'s port', await udpBindable(OSC1) && await tcpBindable(OSC1));
    ok('...and the log says it is off', logs().includes('OSC: off. Settings > OSC turns it on.'));
    ok('...and its counters are there, at zero', s.counters?.packetsIn === 0 && s.counters?.admitted === 0,
       short(s.counters));

    // ---- 2. On -----------------------------------------------------------------------
    let r = await patchOsc({ enabled: true, port: OSC1 });
    ok('turning it on applies at once', r.status === 200 && same(r.body.appliedLive, ['osc']), short(r.body));
    s = await status();
    ok("it listens on UDP and TCP, on the server's own address (bind left empty)",
       s.udp.listening && s.udp.address === `127.0.0.1:${OSC1}` && s.udp.error === null &&
       s.tcp.listening && s.tcp.address === `127.0.0.1:${OSC1}`, short(s));
    ok('...so the port is taken now, UDP and TCP', !(await udpBindable(OSC1)) && !(await tcpBindable(OSC1)));
    ok('...and the log says where', logs().includes(`OSC: listening for UDP on 127.0.0.1:${OSC1}.`) &&
       logs().includes(`OSC: listening for TCP on 127.0.0.1:${OSC1}.`) &&
       logs().includes('OSC: on, admitting this computer only.'));

    // ---- 3. Ping over UDP --------------------------------------------------------------
    const a = await udp();
    const every = [
      { type: 'i', value: 42 }, { type: 'f', value: 1.5 }, S('hello'),
      { type: 'b', value: Buffer.from([0, 1, 2, 0xC0, 0xDB, 255]) }, { type: 'h', value: 1099511627776n },
      { type: 'd', value: 3.25 }, { type: 'T' }, { type: 'F' }, { type: 'N' }, { type: 'I' },
      { type: 't', value: 0x0000000100000002n }, { type: 'c', value: 'x' }, { type: 'r', value: 0x11223344 },
      { type: 'm', value: 0x01020304 }, { type: 'S', value: 'sym' },
    ];
    a.send('/liveplay/ping', every);
    let m = await a.next();
    ok('/liveplay/ping is answered on /liveplay/pong', m && m.address === '/liveplay/pong', m && OSC.describe(m));
    ok('...with the same arguments, every OSC 1.1 type', m && sameArgs(m.args, every), short(m && m.args));
    a.send('/liveplay/ping');
    m = await a.next();
    ok('...and with none', m && m.address === '/liveplay/pong' && m.args.length === 0);
    s = await status();
    let ca = clientAt(s, a.port);
    ok('the client is in the status: UDP, its address, control, not connected, its lease running',
       ca && ca.transport === 'udp' && ca.role === 'control' && ca.connected === false &&
       ca.replyTo === `127.0.0.1:${a.port}` && ca.leaseLeftMs > 25000 && ca.leaseLeftMs <= 30000 &&
       ca.framing === null && ca.packetsIn === 2 && ca.packetsOut === 2, short(ca));
    ok('...and the log admitted it', logs().includes(`OSC: admitted udp 127.0.0.1:${a.port} (control).`));
    a.sendRaw(OSC.bundle([
      OSC.message('/liveplay/ping', [S('one')]),
      OSC.bundle([OSC.message('/liveplay/ping', [S('two')])], 0xFFFFFFFF00000000n),
      OSC.message('/liveplay/ping', [S('three')]),
    ]));
    let got = await a.collect(500);
    ok('a bundle runs its messages in order, a nested one (with a future timetag) included, at once',
       got.map(x => x.args[0]?.value).join() === 'one,two,three', short(got.map(x => OSC.describe(x))));

    // ---- 4. The version ---------------------------------------------------------------
    const version = (await rest('/api/state/summary')).body?.server?.version;
    a.send('/liveplay/version');
    m = await a.next();
    ok('/liveplay/version answers the server\'s version on its own address',
       m && m.address === '/liveplay/version' && m.args[0]?.type === 's' && m.args[0].value === version,
       `${m && OSC.describe(m)} (summary: ${version})`);
    a.send('/liveplay/version', [S('9.9.9')]);
    m = await a.next();
    let j = m ? reply(m) : {};
    ok('writing it is an error, answered on /liveplay/reply/version as {address, status, data}',
       m && m.address === '/liveplay/reply/version' && j.address === '/liveplay/version' && j.status === 'error' &&
       /read-only/.test(j.data?.message), m && m.args[0]?.value);

    // ---- 5. Errors and their budget ------------------------------------------------------------
    a.send('/liveplay/nope');
    m = await a.next();
    j = m ? reply(m) : {};
    ok('an unknown address is answered with an error naming it',
       m && m.address === '/liveplay/reply/nope' && j.status === 'error' && j.data?.message?.includes('/liveplay/nope'),
       m && m.args[0]?.value);
    a.send('/elsewhere/thing');
    m = await a.next();
    ok('...one outside /liveplay/ too, its whole address under /liveplay/reply',
       m && m.address === '/liveplay/reply/elsewhere/thing' && reply(m).address === '/elsewhere/thing', m && m.address);
    const b = await udp();
    for (let k = 0; k < 45; k++) b.send(`/liveplay/nope/${k}`);
    got = await b.collect(700);
    ok('a flood of errors is answered 20 at once (the burst); the rest are not sent',
       got.length >= 20 && got.length <= 23, `${got.length} of 45 answered`);
    s = await status();
    const cb = clientAt(s, b.port);
    ok('...and counted, for the client and in all', cb && cb.errorsSuppressed >= 22 &&
       s.counters.errorsSuppressed >= 22, `${cb?.errorsSuppressed} / ${s.counters?.errorsSuppressed}`);
    ok('...and logged once', count(logs(), `OSC: udp 127.0.0.1:${b.port} is being refused more than 20 times a second`) === 1);
    await sleep(1100);
    b.send('/liveplay/nope');
    m = await b.next();
    ok('...and a second later errors are answered again', m && m.address === '/liveplay/reply/nope');

    // ---- 6. replyPort --------------------------------------------------------------------------
    const c = await udp();
    const d = await udp();
    c.send('/liveplay/replyPort', [{ type: 'i', value: d.port }]);
    await sleep(100);
    c.send('/liveplay/ping', [S('where')]);
    const atD = await d.next(1000), atC = await c.next(300);
    ok('/liveplay/replyPort sends the replies to that port instead',
       atD && atD.address === '/liveplay/pong' && atD.args[0]?.value === 'where' && !atC);
    s = await status();
    ok('...and the status says where they go', clientAt(s, c.port)?.replyTo === `127.0.0.1:${d.port}`,
       short(clientAt(s, c.port)));
    c.send('/liveplay/replyPort', [{ type: 'f', value: 0 }]);
    c.send('/liveplay/ping', [S('home')]);
    m = await c.next();
    ok('0 sends them back to the port it sends from (a float is a number too)',
       m && m.address === '/liveplay/pong' && m.args[0]?.value === 'home' && !(await d.next(200)));
    let refusals = 0;
    for (const bad of [[{ type: 'f', value: 9000.5 }], [S('9000')], [{ type: 'i', value: 70000 }],
                       [{ type: 'i', value: -1 }], []]) {
      c.send('/liveplay/replyPort', bad);
      m = await c.next();
      if (m && m.address === '/liveplay/reply/replyPort' && /takes one number/.test(reply(m).data?.message)) refusals++;
    }
    ok('a port that is not one is refused, saying what it takes', refusals === 5, `${refusals} of 5`);

    // ---- 7. What isn't OSC --------------------------------------------------------------------
    const malformedBefore = (await status()).counters.malformed;
    c.sendRaw(Buffer.from('not osc at all'));
    ok('a packet that is not OSC gets no answer', !(await c.next(400)));
    s = await status();
    ok('...is counted', s.counters.malformed === malformedBefore + 1, `${malformedBefore} -> ${s.counters.malformed}`);
    c.send('/liveplay/ping', [S('still')]);
    m = await c.next();
    ok('...and its sender is still served', m && m.args[0]?.value === 'still');
    const e = await udp();
    e.sendRaw(Buffer.from('garbage'));
    await sleep(300);
    s = await status();
    ok('garbage from a new address makes no client', !clientAt(s, e.port), short(s.clients.map(x => x.address)));
    ok('...and the log says what was dropped',
       logs().includes(`OSC: dropped a packet from udp 127.0.0.1:${e.port} that isn't OSC`));

    // ---- 8. Too big for UDP ------------------------------------------------------------------------
    const blob = Buffer.alloc(9000, 7);
    c.send('/liveplay/ping', [{ type: 'b', value: blob }]);
    m = await c.next();
    j = m ? reply(m) : {};
    ok('an answer over 8 KiB is not sent over UDP: the error says to ask over TCP',
       m && m.address === '/liveplay/reply/ping' && j.status === 'error' && /TCP/.test(j.data?.message) &&
       /8192/.test(j.data?.message), m && m.args[0]?.value);

    // ---- 9. TCP --------------------------------------------------------------------------------------
    const t1 = await tcp('slip');
    t1.send('/liveplay/ping', [S('slip')]);
    m = await t1.next();
    ok('TCP with SLIP: a ping is answered, in SLIP', m && m.address === '/liveplay/pong' && m.args[0]?.value === 'slip');
    const t2 = await tcp('length');
    t2.send('/liveplay/ping', [S('length')]);
    m = await t2.next();
    ok('TCP with a length prefix, on the same port: answered with a length prefix',
       m && m.address === '/liveplay/pong' && m.args[0]?.value === 'length', t2.unreadable || '');
    const t3 = await tcp('slip-noend');
    t3.send('/liveplay/ping', [S('end only')]);
    m = await t3.next();
    ok('SLIP from a sender that only ends packets with END is answered too',
       m && m.address === '/liveplay/pong' && m.args[0]?.value === 'end only');
    s = await status();
    const k1 = clientAt(s, t1.port), k2 = clientAt(s, t2.port);
    ok('each connection is a client, with its framing and no lease',
       k1?.transport === 'tcp' && k1.framing === 'slip' && k2?.framing === 'lengthPrefix' &&
       k1.leaseLeftMs === null && k1.role === 'control', short([k1, k2]));
    t1.send('/liveplay/ping', [{ type: 'b', value: blob }]);
    m = await t1.next();
    ok('over TCP an answer of any size comes back whole', m && m.address === '/liveplay/pong' &&
       Buffer.isBuffer(m.args[0]?.value) && m.args[0].value.equals(blob));
    t1.send('/liveplay/replyPort', [{ type: 'i', value: 9000 }]);
    m = await t1.next();
    ok('/liveplay/replyPort over TCP is refused: replies come back on the connection',
       m && m.address === '/liveplay/reply/replyPort' && /for UDP/.test(reply(m).data?.message));
    const pieces = OSC.slipFrame(OSC.message('/liveplay/ping', [S('pieces')]));
    for (const part of [pieces.subarray(0, 5), pieces.subarray(5, 13), pieces.subarray(13)]) {
      t1.writeRaw(part);
      await sleep(60);
    }
    m = await t1.next();
    ok('a packet split across reads is put back together', m && m.args[0]?.value === 'pieces');
    t2.sendPacket(OSC.bundle([OSC.message('/liveplay/ping', [S('b1')]), OSC.message('/liveplay/ping', [S('b2')])]));
    got = await t2.collect(400);
    ok('a bundle over TCP runs in order', got.map(x => x.args[0]?.value).join() === 'b1,b2');
    const g = await tcp('raw');
    g.writeRaw(Buffer.from('GET / HTTP/1.1\r\n\r\n'));
    ok('a connection that does not speak OSC is closed', await g.waitClosed());
    ok('...and the log says why', logs().includes('what it sent is not OSC (neither SLIP nor a length prefix)'));
    t3.end();
    ok('a TCP client that hangs up is gone from the status',
       await eventually(async () => !clientAt(await status(), t3.port), 2000) &&
       logs().includes(`OSC: closed tcp 127.0.0.1:${t3.port}: it closed the connection.`));

    // ---- 10. The allow-list --------------------------------------------------------------------------
    r = await patchOsc({ allow: [{ cidr: '10.99.0.0/16', role: 'control' }] });
    ok('an allow-list that leaves this computer out closes its TCP clients',
       r.status === 200 && await t1.waitClosed() && await t2.waitClosed());
    s = await status();
    ok('...and forgets every client', same(s.clients, []), short(s.clients));
    ok('...saying why', logs().includes(`OSC: forgot udp 127.0.0.1:${a.port}: the allow-list (osc.allow) no longer admits it.`) &&
       logs().includes(`OSC: closed tcp 127.0.0.1:${t1.port}: the allow-list (osc.allow) no longer admits it.`) &&
       logs().includes('OSC: now admitting 10.99.0.0/16 (control).'));
    const refusedBefore = s.counters.refused;
    a.send('/liveplay/ping');
    a.send('/liveplay/nope');
    ok('a source the allow-list does not admit is never answered, not even with an error', !(await a.next(500)));
    s = await status();
    ok('...is counted, and makes no client', s.counters.refused === refusedBefore + 2 && same(s.clients, []),
       `${refusedBefore} -> ${s.counters.refused}`);
    const t4 = await tcp('slip');
    ok('...and its TCP connections are closed at once', await t4.waitClosed());
    ok('...logged once a minute each way',
       count(logs(), "OSC: ignoring UDP from 127.0.0.1: the allow-list (osc.allow) doesn't admit it.") === 1 &&
       count(logs(), "OSC: closed a TCP connection from 127.0.0.1: the allow-list (osc.allow) doesn't admit it.") === 1);
    r = await patchOsc({ allow: [{ cidr: '127.0.0.1', role: 'read' }] });
    const t5 = await tcp('slip');
    t5.send('/liveplay/ping', [S('reader')]);
    m = await t5.next();
    a.send('/liveplay/version');
    const mv = await a.next();
    s = await status();
    ok('admitted to read: ping and the version still answer', m?.args[0]?.value === 'reader' &&
       mv?.address === '/liveplay/version' && clientAt(s, t5.port)?.role === 'read' &&
       clientAt(s, a.port)?.role === 'read', short(s.clients));
    r = await patchOsc({ allow: null });
    s = await status();
    ok('back to this computer only: the connection stays open, and now has control',
       !t5.closed && clientAt(s, t5.port)?.role === 'control');

    // ---- 11. The lease -------------------------------------------------------------------------------
    r = await patchOsc({ leaseSeconds: 5 });
    const L = await udp();
    L.send('/liveplay/ping');
    await L.next();
    await sleep(3000);
    L.send('/liveplay/ping');
    await L.next();
    const last = Date.now();
    await sleep(Math.max(0, last + 4300 - Date.now()));
    ok('a UDP client is kept while its lease runs, renewed by any packet', !!clientAt(await status(), L.port));
    await sleep(Math.max(0, last + 6000 - Date.now()));
    s = await status();
    ok('...and forgotten leaseSeconds after its last packet', !clientAt(s, L.port) && s.counters.expired >= 1,
       `expired ${s.counters.expired}`);
    ok('...saying why', logs().includes(`OSC: forgot udp 127.0.0.1:${L.port}: nothing from it for 5 s (osc.leaseSeconds).`));
    ok('a TCP client is not: its lease is its connection', !t5.closed && !!clientAt(s, t5.port));
    r = await patchOsc({ leaseSeconds: null });

    // ---- 12. maxClients ------------------------------------------------------------------------------
    // Off and on again forgets every client, so the count is known.
    r = await patchOsc({ enabled: false });
    ok('turning it off closes its TCP clients', await t5.waitClosed());
    ok('...and says so', logs().includes(`OSC: closed tcp 127.0.0.1:${t5.port}: OSC was turned off.`),
       lineWith(logs(), `tcp 127.0.0.1:${t5.port}`));
    r = await patchOsc({ enabled: true, maxClients: 2 });
    s = await status();
    ok('turned on again, it starts with no clients', s.udp.listening && same(s.clients, []), short(s.clients));
    const f1 = await udp(), f2 = await udp(), f3 = await udp();
    f1.send('/liveplay/ping');
    f2.send('/liveplay/ping');
    const p1 = await f1.next(), p2 = await f2.next();
    f3.send('/liveplay/ping');
    m = await f3.next();
    ok('past maxClients a new UDP client is told why',
       p1?.address === '/liveplay/pong' && p2?.address === '/liveplay/pong' &&
       m?.address === '/liveplay/reply/ping' && /already talking to 2 OSC clients/.test(reply(m).data?.message),
       m && m.args[0]?.value);
    const f4 = await tcp('slip');
    ok('...and a new TCP connection is closed', await f4.waitClosed());
    s = await status();
    ok('...counted, and nobody already here is dropped', s.clients.length === 2 && s.counters.overCapacity >= 2,
       `${s.clients.length} clients, overCapacity ${s.counters.overCapacity}`);
    r = await patchOsc({ maxClients: null });

    // ---- 13. Rebinding ---------------------------------------------------------------------------------
    const tA = await tcp('slip');
    tA.send('/liveplay/ping');
    await tA.next();
    const u = await udp();
    u.send('/liveplay/ping');
    await u.next();
    const uid = clientAt(await status(), u.port)?.id;
    r = await patchOsc({ port: OSC2 });
    s = await status();
    ok('a new port: it listens there', s.udp.address === `127.0.0.1:${OSC2}` && s.udp.listening &&
       s.tcp.address === `127.0.0.1:${OSC2}` && s.tcp.listening, short(s));
    ok('...the old port is free', await udpBindable(OSC1) && await tcpBindable(OSC1));
    ok('...its TCP clients were closed', await tA.waitClosed());
    ok('...its UDP clients kept', uid !== undefined && s.clients.some(x => x.id === uid));
    u.send('/liveplay/ping', [S('moved')], OSC2);
    m = await u.next();
    ok('...and answered on the new port', m?.args[0]?.value === 'moved');
    const tB = await tcp('slip', OSC2);
    r = await patchOsc({ port: OSC2 });
    await sleep(300);
    tB.send('/liveplay/ping', [S('kept')]);
    m = await tB.next();
    ok('saving settings that change nothing closes nothing', r.status === 200 && !tB.closed && m?.args[0]?.value === 'kept');
    r = await patchOsc({ udp: false });
    s = await status();
    ok('UDP off: no UDP socket, its clients forgotten, TCP untouched',
       s.udp.listening === false && s.udp.address === null && !s.clients.some(x => x.transport === 'udp') &&
       !tB.closed && await udpBindable(OSC2), short(s));
    r = await patchOsc({ udp: null });
    s = await status();
    ok('...and on again', s.udp.listening && s.udp.address === `127.0.0.1:${OSC2}`);

    // ---- 14. A port that's taken --------------------------------------------------------------------
    const held = await hold(OSC3);
    r = await patchOsc({ port: OSC3 });
    o = await oscStatus();
    s = o.status || {};
    ok("a port that's taken: not listening, and the status says why",
       r.status === 200 && !s.udp.listening && new RegExp(`UDP could not listen on 127\\.0\\.0\\.1:${OSC3}`).test(s.udp.error) &&
       !s.tcp.listening && new RegExp(`TCP could not listen on 127\\.0\\.0\\.1:${OSC3}`).test(s.tcp.error), short(s));
    ok('...while the plugin runs on, and the log says it will try again',
       o.state === 'running' && logs().includes('Trying again every 5 s.'));
    await held.release();
    ok('once the port is free, it is taken within the retry',
       await eventually(async () => { const x = await status(); return x.udp.listening && x.tcp.listening; }, 7000));
    const v = await udp();
    v.send('/liveplay/ping', [S('retried')], OSC3);
    m = await v.next();
    ok('...and answers', m?.args[0]?.value === 'retried');
    r = await patchOsc({ port: Number(PORT) });
    s = await status();
    ok("LivePlay's own HTTP port: TCP can't have it and says so; UDP can",
       s.udp.listening && !s.tcp.listening && /TCP could not listen/.test(s.tcp.error), short(s));
    ok('...and the HTTP server is untouched', (await rest('/api/health')).status === 200);
    r = await patchOsc({ port: OSC1 });

    // ---- 15. IPv6 ------------------------------------------------------------------------------------------
    r = await patchOsc({ bind: '::1' });
    s = await status();
    ok('an IPv6 address: it listens there', s.udp.address === `[::1]:${OSC1}` && s.udp.listening &&
       s.tcp.address === `[::1]:${OSC1}` && s.tcp.listening, short(s));
    const w6 = await udp('udp6', '::1');
    w6.send('/liveplay/ping', [S('v6')], OSC1, '::1');
    m = await w6.next();
    const t6 = await tcp('length', OSC1, '::1');
    t6.send('/liveplay/ping', [S('v6 tcp')]);
    const m6 = await t6.next();
    s = await status();
    ok('...and answers over UDP and TCP, this computer admitted as ::1',
       m?.args[0]?.value === 'v6' && m6?.args[0]?.value === 'v6 tcp' && !!clientAt(s, w6.port, '::1'),
       short(s.clients));
    r = await patchOsc({ bind: null });
    s = await status();
    ok('...and back on the server\'s own address', s.udp.address === `127.0.0.1:${OSC1}` && await t6.waitClosed());

    // ---- 16. The login --------------------------------------------------------------------------------------
    const password = 'osc-net-pass-1';
    r = await rest('/api/users', { method: 'POST', body: { name: 'oscadmin', password, role: 'admin' } });
    ok('an administrator is created (the login is on)', r.status === 200 || r.status === 201, `HTTP ${r.status}`);
    r = await rest('/api/auth/login', { method: 'POST', body: { name: 'oscadmin', password } });
    session = r.body?.token;
    r = await rest('/api/tokens', { method: 'POST', body: { name: 'osc-net-1', password } });
    const api1 = r.body?.token, api1Id = r.body?.id;
    ok('an API token is issued', !!api1 && !!session, `HTTP ${r.status}`);
    const kq = await udp();
    kq.send('/liveplay/version');
    m = await kq.next();
    j = m ? reply(m) : {};
    ok("a client that hasn't connected is denied, and told to connect",
       m?.address === '/liveplay/reply/version' && j.status === 'denied' && /\/liveplay\/connect/.test(j.data?.message),
       m && m.args[0]?.value);
    kq.send('/liveplay/ping');
    m = await kq.next();
    ok('...though ping still answers', m?.address === '/liveplay/pong');
    const denied = async (args) => {
      kq.send('/liveplay/connect', args);
      const x = await kq.next();
      return x?.address === '/liveplay/reply/connect' ? reply(x) : {};
    };
    j = await denied([S('not-a-token')]);
    ok('a token that is not valid is denied', j.status === 'denied' && /not a valid token/.test(j.data?.message), short(j));
    j = await denied([S(session)]);
    ok("a person's sign-in is denied: OSC takes API tokens only (D-28)",
       j.status === 'denied' && /person's sign-in/.test(j.data?.message), short(j));
    j = await denied([]);
    ok('a connect without a token is an error', j.status === 'error' && /takes one string/.test(j.data?.message), short(j));
    j = await denied([S(api1)]);
    ok('an API token connects: ok, and the login is on', j.status === 'ok' && j.data?.login === true &&
       j.address === '/liveplay/connect', short(j));
    s = await status();
    ok('...the status says it is connected', clientAt(s, kq.port)?.connected === true);
    kq.send('/liveplay/version');
    m = await kq.next();
    ok('...and it may read', m?.address === '/liveplay/version' && m.args[0]?.value === version, m && OSC.describe(m));
    r = await rest(`/api/tokens/${encodeURIComponent(api1Id)}`, { method: 'DELETE' });
    kq.send('/liveplay/version');
    m = await kq.next();
    j = m ? reply(m) : {};
    ok('its token revoked, it is denied at once', r.status === 200 && j.status === 'denied' &&
       /no longer valid/.test(j.data?.message), m && m.args[0]?.value);
    s = await status();
    ok('...and no longer connected', clientAt(s, kq.port)?.connected === false);
    r = await rest('/api/tokens', { method: 'POST', body: { name: 'osc-net-2', password } });
    const api2 = r.body?.token;
    j = await denied([S(api2)]);
    kq.send('/liveplay/disconnect');
    kq.send('/liveplay/version');
    m = await kq.next();
    ok('/liveplay/disconnect forgets the token', j.status === 'ok' && reply(m || { args: [] }).status === 'denied',
       m && m.args[0]?.value);
    const text = logs();
    ok('no token, nor the sign-in, is ever in the log, though every message is (debug)',
       !text.includes(api1) && !text.includes(api2) && !text.includes(session) &&
       text.includes(`OSC: udp 127.0.0.1:${kq.port} /liveplay/connect (token not logged) -> sent `),
       lineWith(text, '/liveplay/connect (token not logged)'));
    ok('...though the connections and refusals are',
       text.includes(`OSC: udp 127.0.0.1:${kq.port} connected with an API token.`) &&
       text.includes(`OSC: udp 127.0.0.1:${kq.port} was refused a connection: the token is not valid.`) &&
       text.includes(`OSC: udp 127.0.0.1:${kq.port} disconnected; its API token is forgotten.`));

    // ---- 17. Off ------------------------------------------------------------------------------------------------
    const tz = await tcp('slip');
    tz.send('/liveplay/ping');
    await tz.next();
    r = await patchOsc({ enabled: false });
    s = await status();
    ok('turned off: nothing listens, no client is left',
       r.status === 200 && !s.udp.listening && !s.tcp.listening && s.udp.address === null && same(s.clients, []) &&
       await udpBindable(OSC1) && await tcpBindable(OSC1) && await tz.waitClosed(), short(s));
    ok('...and the log says so', logs().includes(`OSC: closed tcp 127.0.0.1:${tz.port}: OSC was turned off.`) &&
       logs().includes('OSC: off.'));

    // ---- 18. On again, then the server quits -------------------------------------------------------------------------
    r = await patchOsc({ enabled: true });
    const tq = await tcp('slip');
    tq.send('/liveplay/ping');
    m = await tq.next();
    ok('on again, it answers', m?.address === '/liveplay/pong');

    const asked = Date.now();
    await askToQuit(pid);
    await eventually(() => !isAlive(pid), 15000);
    ok('the server quits', !isAlive(pid), `${Date.now() - asked} ms`);
    const finalLog = logs();
    ok('its OSC sockets close before the control server stops',
       inOrder(finalLog.slice(finalLog.lastIndexOf('OSC: on,')), [
         `OSC: closed tcp 127.0.0.1:${tq.port}: OSC was turned off.`, 'OSC: stopped.',
         "Service plugin 'osc' stopped.", 'Control server stopped.', 'Bye.']));
    ok('...and the connection was closed', await tq.waitClosed());
    const fresh = crashLogs([dataDir, path.dirname(EXE)]).filter(f => !crashBefore.includes(f));
    ok('no crash log was written', fresh.length === 0, fresh.join(', '));
  } catch (err) {
    ok('the suite ran to the end', false, err?.stack ?? String(err));
  } finally {
    for (const c of opened) c.close();
    if (pid && isAlive(pid)) { try { process.kill(pid); } catch { /* gone */ } }
    await sleep(300);
    if (failures) console.log(`server files kept in ${root}`);
    else { try { fs.rmSync(root, { recursive: true, force: true }); } catch { /* in use */ } }
  }
  console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
  process.exit(failures ? 1 : 0);
})();

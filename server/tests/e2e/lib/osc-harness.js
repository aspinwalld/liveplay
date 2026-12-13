// What the OSC end-to-end suites from WP6 on share: a scratch server launched
// as the app launches it, REST as a LAN client calls it, OSC clients over UDP
// and TCP that keep what arrives in order, a WebSocket, a silent WAV, and the
// checks' bookkeeping. No npm dependency.
//
//   const H = require('./lib/osc-harness')({ port, exe });
'use strict';
const fs    = require('fs');
const path  = require('path');
const dgram = require('dgram');
const net   = require('net');
const { spawn, execFile } = require('child_process');
const OSC   = require('./osc');

module.exports = function harness({ port, exe }) {
  const PORT = String(port);
  const EXE  = path.resolve(exe);   // resolved: `start` on Windows reads a forward slash as a switch
  const BASE = `http://127.0.0.1:${PORT}`;
  const OSC1 = Number(PORT) + 10;

  const H = { PORT, EXE, BASE, OSC1, OSC, failures: 0, session: null, opened: [] };

  H.ok = (name, pass, detail = '') => {
    console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}   ${detail}`);
    if (!pass) H.failures++;
    return !!pass;
  };
  H.sleep = ms => new Promise(r => setTimeout(r, ms));
  H.short = (v, n = 240) => {
    const s = typeof v === 'string' ? v : JSON.stringify(v, (k, x) => typeof x === 'bigint' ? String(x) : x);
    return s && s.length > n ? s.slice(0, n) + '…' : s;
  };
  H.eventually = async (test, ms = 5000) => {
    const until = Date.now() + ms;
    for (;;) {
      if (await test()) return true;
      if (Date.now() > until) return false;
      await H.sleep(50);
    }
  };

  // ---- The server ---------------------------------------------------------------

  // Launched the way the app launches it: on Windows in a console window of its
  // own, because closing that window is what a clean stop goes through.
  H.startServer = async (dataDir, logFile) => {
    const pidFile = path.join(dataDir, 'pid.json');
    const args = ['--port', PORT, '--bind', '127.0.0.1', '--data-dir', dataDir, '--pidfile', pidFile, '--verbose'];
    if (process.platform === 'win32') {
      spawn('cmd.exe', ['/c', 'start', '', '/D', path.dirname(EXE), EXE, ...args],
            { detached: true, stdio: 'ignore', windowsHide: false }).unref();
    } else {
      const log = fs.openSync(logFile, 'a');
      spawn(EXE, args, { detached: true, stdio: ['ignore', log, log] }).unref();
    }
    for (let i = 0; i < 100; i++) {
      try { return JSON.parse(fs.readFileSync(pidFile, 'utf8')).pid; } catch { await H.sleep(100); }
    }
    throw new Error('the server never wrote its pidfile');
  };
  H.isAlive = (pid) => { try { process.kill(pid, 0); return true; } catch { return false; } };
  H.logsText = (dataDir, logFile) => {
    const files = [logFile];
    const dir = path.join(dataDir, 'logs');
    if (fs.existsSync(dir)) files.push(...fs.readdirSync(dir).map(f => path.join(dir, f)));
    return files.filter(f => fs.existsSync(f)).map(f => fs.readFileSync(f, 'utf8')).join('\n');
  };
  // A clean stop. On Windows, node's kill() is a hard terminate, so this joins
  // the server's console and sends the Ctrl+Break its handler shuts down on.
  H.askToQuit = (pid) => new Promise((resolve) => {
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
  H.crashLogs = (dirs) => dirs.flatMap((d) => {
    const logs = path.join(d, 'crash-logs');
    return fs.existsSync(logs) ? fs.readdirSync(logs).map(f => path.join(logs, f)) : [];
  });

  // REST as a client on the LAN would call it; H.session once the login is on.
  H.rest = async (p, { method = 'GET', body, as } = {}) => {
    const headers = { 'content-type': 'application/json' };
    const t = as === undefined ? H.session : as;
    if (t) headers.Authorization = `Bearer ${t}`;
    // A time limit, so a server that hangs fails a check rather than the run.
    const r = await fetch(BASE + p, { method, headers, body: body === undefined ? undefined : JSON.stringify(body),
                                     signal: AbortSignal.timeout(30000) });
    const text = await r.text();
    let parsed; try { parsed = JSON.parse(text); } catch { parsed = text; }
    return { status: r.status, body: parsed, text };
  };
  H.patchOsc = (osc) => H.rest('/api/server/config', { method: 'PATCH', body: { osc } });
  H.summary = async () => (await H.rest('/api/state/summary')).body || {};

  // A WebSocket, keeping every text frame; send() is a command as the desktop sends it.
  H.socket = (token) => {
    const frames = [];
    const ws = new WebSocket(`ws://127.0.0.1:${PORT}/ws${token ? `?access_token=${encodeURIComponent(token)}` : ''}`);
    ws.addEventListener('message', (e) => { if (typeof e.data === 'string') frames.push(e.data); });
    const opened = new Promise((res, rej) => {
      ws.addEventListener('open', res);
      ws.addEventListener('error', () => rej(new Error('the socket did not open')));
    });
    const s = { ws, frames, opened, send: (m) => ws.send(JSON.stringify(m)), close: () => ws.close() };
    H.opened.push(s);
    return s;
  };

  // `seconds` of 48 kHz stereo silence.
  H.writeWav = (file, seconds) => {
    const rate = 48000, ch = 2, n = Math.floor(rate * seconds);
    const data = Buffer.alloc(n * ch * 2);
    const h = Buffer.alloc(44);
    h.write('RIFF', 0); h.writeUInt32LE(36 + data.length, 4); h.write('WAVE', 8);
    h.write('fmt ', 12); h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(ch, 22);
    h.writeUInt32LE(rate, 24); h.writeUInt32LE(rate * ch * 2, 28); h.writeUInt16LE(ch * 2, 32);
    h.writeUInt16LE(16, 34); h.write('data', 36); h.writeUInt32LE(data.length, 40);
    fs.writeFileSync(file, Buffer.concat([h, data]));
  };

  // ---- OSC clients ---------------------------------------------------------------

  // Messages as they arrive, bundles opened; next() takes the oldest.
  const inbox = () => {
    const items = [];
    return {
      items,
      push(buf) {
        try { items.push(...OSC.messages(OSC.decode(buf))); } catch { items.push({ address: '(not OSC)', args: [] }); }
      },
      async next(ms = 3000) {
        const until = Date.now() + ms;
        while (!items.length && Date.now() < until) await H.sleep(5);
        return items.shift() || null;
      },
      async collect(ms) { await H.sleep(ms); return items.splice(0); },
      drain() { items.splice(0); },
    };
  };

  H.udp = async (host = '127.0.0.1') => {
    const sock = dgram.createSocket('udp4');
    const box = inbox();
    sock.on('message', (buf) => box.push(buf));
    sock.on('error', () => {});
    await new Promise((res) => sock.bind(0, host, res));
    const c = {
      ...box,
      port: sock.address().port,
      send(address, args = [], to = OSC1) { sock.send(OSC.message(address, args), to, host); },
      // Sends, then the first answer (or null).
      async ask(address, args = [], ms = 3000) { box.drain(); this.send(address, args); return box.next(ms); },
      close() { try { sock.close(); } catch { /* closed */ } },
    };
    H.opened.push(c);
    return c;
  };

  H.tcp = async (host = '127.0.0.1') => {
    const sock = net.connect(OSC1, host);
    const box = inbox();
    const reader = new OSC.SlipReader();
    sock.on('data', (chunk) => { for (const p of reader.feed(chunk)) box.push(p); });
    sock.on('error', () => {});
    await new Promise((res) => { sock.once('connect', res); sock.once('close', res); });
    const c = {
      ...box,
      port: sock.localPort,
      send(address, args = []) { sock.write(OSC.slipFrame(OSC.message(address, args))); },
      async ask(address, args = [], ms = 5000) { box.drain(); this.send(address, args); return box.next(ms); },
      close() { sock.destroy(); },
    };
    H.opened.push(c);
    return c;
  };

  // ---- Clients that keep every packet, with when it came (WP8) ----------------------
  // The ones above open bundles and keep no times. These keep, for each packet,
  // when it arrived (performance.now()), its size, whether it was a bundle, its
  // messages, and the port it came from.

  const packet = (buf, from = 0) => {
    let msgs;
    try { msgs = OSC.messages(OSC.decode(buf)); } catch { msgs = [{ address: '(not OSC)', args: [] }]; }
    return { at: performance.now(), size: buf.length, bundle: buf.toString('latin1', 0, 8) === '#bundle\0', msgs, from };
  };

  H.udpTimed = async () => {
    const sock = dgram.createSocket('udp4');
    const packets = [];
    sock.on('message', (buf, rinfo) => packets.push(packet(buf, rinfo.port)));
    sock.on('error', () => {});
    await new Promise((res) => sock.bind(0, '127.0.0.1', res));
    const c = {
      packets, port: sock.address().port,
      send(address, args = []) { sock.send(OSC.message(address, args), OSC1, '127.0.0.1'); },
      close() { try { sock.close(); } catch { /* closed */ } },
    };
    H.opened.push(c);
    return c;
  };

  H.tcpTimed = async () => {
    const sock = net.connect(OSC1, '127.0.0.1');
    const packets = [];
    const reader = new OSC.SlipReader();
    sock.on('data', (chunk) => { for (const p of reader.feed(chunk)) packets.push(packet(p, OSC1)); });
    sock.on('error', () => {});
    await new Promise((res) => { sock.once('connect', res); sock.once('close', res); });
    const c = {
      packets, sock, port: sock.localPort,
      send(address, args = []) { sock.write(OSC.slipFrame(OSC.message(address, args))); },
      close() { sock.destroy(); },
    };
    H.opened.push(c);
    return c;
  };

  // A timed client's messages (from packet `from` on); its pushes (no replies);
  // those on one address.
  H.msgs = (c, from = 0) => c.packets.slice(from).flatMap(p => p.msgs);
  H.pushes = (c, from = 0) => H.msgs(c, from).filter(m => !m.address.startsWith('/liveplay/reply/'));
  H.on = (c, address, from = 0) => H.msgs(c, from).filter(m => m.address === address);
  // What `test` returns once it is truthy, checked every 2 ms; null after `ms`.
  H.waitFor = async (test, ms = 3000) => {
    const end = Date.now() + ms;
    for (;;) {
      const v = test();
      if (v) return v;
      if (Date.now() > end) return null;
      await H.sleep(2);
    }
  };
  // Sends from a timed client, and waits for the answer on /liveplay/reply/….
  H.askTimed = async (c, address, args = []) => {
    const from = c.packets.length;
    const answer = `/liveplay/reply/${address.replace(/^\/liveplay\//, '')}`;
    c.send(address, args);
    const m = await H.waitFor(() => H.msgs(c, from).find(x => x.address === answer));
    return m ? H.reply(m) : { status: 'no answer' };
  };
  // Until a timed client has had nothing for `ms` (true), at most `most` (false).
  H.quiet = async (c, ms, most) => {
    const end = Date.now() + most;
    for (;;) {
      await H.sleep(100);
      const last = c.packets.at(-1)?.at ?? 0;
      if (c.packets.length && performance.now() - last > ms) return true;
      if (Date.now() > end) return false;
    }
  };

  // The JSON of a /liveplay/reply/… message.
  H.reply = (m) => { try { return JSON.parse(m.args[0].value); } catch { return {}; } };
  H.S = (value) => ({ type: 's', value });
  H.F = (value) => ({ type: 'f', value });
  H.I = (value) => ({ type: 'i', value });

  H.closeAll = () => { for (const c of H.opened) { try { c.close(); } catch { /* closed */ } } };
  return H;
};

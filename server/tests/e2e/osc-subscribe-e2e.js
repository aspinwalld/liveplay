// The OSC interface's subscriptions (OSC WP8) in a real server, over UDP and TCP:
//   * /liveplay/subscribe answers ok with the pattern and its rate (with
//     /liveplay/alwaysReply 1), then sends what the pattern reaches (the
//     snapshot), each value once;
//   * a change reaches a subscriber once, within 40 ms of the WebSocket frame
//     that announced it (a state value);
//   * a playing cue's time values at the rate asked for: 10 Hz is 30 in 3 s,
//     4 Hz is 12 (each ±10 %); a rate over the server's meterHz is capped at
//     it, and sent at it; stopped, they stop;
//   * `//` reaches every value and /liveplay/cuelist/changed, never a meter or
//     a notification; /liveplay/notify/* is sent the notifications, as JSON;
//   * a meter subscription names WP10; a pattern that reaches nothing, a bad
//     rate, and unsubscribing what it hasn't are refused; unsubscribing one
//     pattern, then all;
//   * osc.maxPatternsPerClient, applied live;
//   * /liveplay/bundles 1: bundles of at most 1400 bytes; /liveplay/booleans
//     tf: on and off as T and F, pushed and read; /liveplay/disconnect resets
//     both and ends the subscriptions;
//   * /api/osc/status: each client's subscriptions, bundles and booleans, the
//     watcher, the counters and the UDP socket's receive buffer;
//   * osc.clientBytesPerSecond paces a big snapshot: a quarter second's bytes
//     at once, then the rate;
//   * a TCP subscriber that stops reading is closed (it took nothing for 2 s),
//     saying why; one that reads is not;
//   * a UDP client's subscriptions end with its lease (osc.leaseSeconds 5);
//     one that keeps sending keeps them;
//   * with the login on, a client connected with an API token is sent nothing
//     more once that token is revoked, and the log says so without the token.
//
// usage: node osc-subscribe-e2e.js <port> <serverExe>
//        (never 4480: that may be the live app). OSC uses <port>+10, on
//        127.0.0.1 only.
'use strict';
const fs    = require('fs');
const os    = require('os');
const path  = require('path');
const { performance } = require('perf_hooks');

const PORT = process.argv[2];
if (!PORT || PORT === '4480' || !process.argv[3]) {
  console.error('usage: node osc-subscribe-e2e.js <port other than 4480> <serverExe>');
  process.exit(2);
}
const H = require('./lib/osc-harness')({ port: PORT, exe: process.argv[3] });
const { ok, sleep, short, rest, S, F, I, pushes, on, waitFor, quiet } = H;
// Clients that keep every packet, with when it came (lib/osc-harness.js).
const udpClient = H.udpTimed, tcpClient = H.tcpTimed, ask = H.askTimed;

// A WebSocket keeping its doc_patch frames, with when each came.
const socket = () => {
  const frames = [];
  const ws = new WebSocket(`ws://127.0.0.1:${PORT}/ws`);
  ws.addEventListener('message', (e) => {
    if (typeof e.data !== 'string') return;
    const at = performance.now();
    try {
      const f = JSON.parse(e.data);
      if (f.type === 'doc_patch') frames.push({ at, ...f });
    } catch { /* not JSON */ }
  });
  const opened = new Promise((res, rej) => {
    ws.addEventListener('open', res);
    ws.addEventListener('error', () => rej(new Error('the socket did not open')));
  });
  const s = { frames, opened, close: () => ws.close() };
  H.opened.push(s);
  return s;
};

const value = (m) => m?.args?.[0]?.value;
const typeOf = (m) => m?.args?.[0]?.type;

(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-osc-subscribe-'));
  const dataDir = path.join(root, 'data');
  const showDir = path.join(root, 'show');
  for (const d of [dataDir, showDir]) fs.mkdirSync(d);
  const logFile = path.join(root, 'server.log');
  const wav = path.join(showDir, 'silence.wav');
  H.writeWav(wav, 30);
  const crashBefore = H.crashLogs([dataDir, path.dirname(H.EXE)]);
  let pid = 0;

  const cue = (uuid, name) => ({
    uuid, type: 'audio', displayName: name, mediaServerPath: wav.replace(/\\/g, '/'),
    endBehavior: { action: 'nothing' }, duckingBehavior: { mode: 'no-ducking' },
  });
  const show = (n) => ({
    name: 'osc-subscribe', version: '2.6.0', busSchema: 2, folderPath: showDir.replace(/\\/g, '/'),
    settings: { indexDisplayStart: 1 },
    items: Array.from({ length: n }, (_, k) => cue(`cue-${k + 1}`, `Cue ${k + 1}`)),
  });
  const rename = (uuid, name) => rest(`/api/project/items/${uuid}`, { method: 'PATCH', body: { displayName: name } });
  const play = (uuid) => rest(`/api/project/items/${uuid}/play`, { method: 'POST' });
  const stopAll = () => rest('/api/transport/stop_all', { method: 'POST', body: { fade_ms: 0 } });
  const showmode = (on) => rest('/api/ui/showmode', { method: 'POST', body: { enabled: on } });
  const status = async () => (await rest('/api/osc/status')).body?.status || {};
  const clientAt = async (port) => (await status()).clients?.find(c => c.address === `127.0.0.1:${port}`);

  try {
    pid = await H.startServer(dataDir, logFile);
    ok('the server answers', await H.eventually(async () => {
      try { return (await fetch(H.BASE + '/api/health', { signal: AbortSignal.timeout(5000) })).ok; } catch { return false; }
    }, 10000));
    let r = await H.patchOsc({ enabled: true, port: H.OSC1 });
    ok('OSC is on', r.status === 200, short(r.body));
    r = await rest('/api/project/document', { method: 'PUT', body: show(3) });
    ok('a show is accepted', r.status === 200, `HTTP ${r.status} ${short(r.body)}`);
    await showmode(false);
    await sleep(800);
    let j, m;

    // ---- 1. Subscribing: the answer, then the snapshot ------------------------------------------
    const a = await udpClient();
    await ask(a, '/liveplay/alwaysReply', [I(1)]);
    j = await ask(a, '/liveplay/subscribe', [S('/liveplay/cue/1/name')]);
    ok('/liveplay/subscribe answers ok, with the pattern and its rate (10 Hz unless asked)',
       j.status === 'ok' && j.data?.pattern === '/liveplay/cue/1/name' && j.data?.hz === 10, short(j));
    m = await waitFor(() => on(a, '/liveplay/cue/1/name')[0]);
    ok('...then the value it reaches (the snapshot)', value(m) === 'Cue 1', short(m));
    await sleep(300);
    ok('...once, and nothing it didn\'t ask for', pushes(a).length === 1, short(pushes(a).map(x => x.address)));

    // ---- 2. A change: once, within 40 ms of its frame ------------------------------------------------
    const ws = socket();
    await ws.opened;
    const latency = [];
    let once = true;
    for (let k = 1; k <= 10; k++) {
      const name = `Cue 1 take ${k}`;
      await rename('cue-1', name);
      const frame = await waitFor(() => ws.frames.find(f => f.op === 'item_updated' && f.patch?.displayName === name));
      const pushed = await waitFor(() => a.packets.find(p => p.msgs.some(x => x.address === '/liveplay/cue/1/name' && value(x) === name)));
      latency.push(frame && pushed ? pushed.at - frame.at : Infinity);
      await sleep(120);
      once = once && on(a, '/liveplay/cue/1/name').filter(x => value(x) === name).length === 1;
    }
    ok('a change reaches a subscriber once', once);
    ok('...within 40 ms of the WebSocket frame that announced it', Math.max(...latency) <= 40,
       latency.map(x => x.toFixed(1)).join(' ') + ' ms');

    // ---- 3. Time values at their rate ------------------------------------------------------------------
    const t10 = await udpClient(), t4 = await udpClient(), fast = await udpClient();
    for (const c of [t10, t4, fast]) await ask(c, '/liveplay/alwaysReply', [I(1)]);
    j = await ask(t10, '/liveplay/subscribe', [S('/liveplay/cue/1/elapsed'), F(10)]);
    const j4 = await ask(t4, '/liveplay/subscribe', [S('/liveplay/cue/1/elapsed'), I(4)]);
    ok('a rate may be given, a float or an int', j.data?.hz === 10 && j4.data?.hz === 4, `${short(j)} ${short(j4)}`);
    j = await ask(fast, '/liveplay/subscribe', [S('/liveplay/cue/1/remaining'), I(1000)]);
    const meterHz = (await H.summary()).server?.meterBroadcastHz;
    ok('...one above the server\'s meterHz is capped at it', j.status === 'ok' && j.data?.hz === meterHz,
       `${short(j)}; meterHz ${meterHz}`);
    r = await play('cue-1');
    ok('cue 1 plays', r.status === 200, short(r.body));
    await sleep(700);
    const from = performance.now();
    await sleep(3000);
    const within = (c, address) => c.packets.filter(p => p.at >= from && p.at < from + 3000).flatMap(p => p.msgs)
      .filter(x => x.address === address);
    const e10 = within(t10, '/liveplay/cue/1/elapsed'), e4 = within(t4, '/liveplay/cue/1/elapsed');
    const rFast = within(fast, '/liveplay/cue/1/remaining');
    ok('a playing cue\'s elapsed at 10 Hz: 30 in 3 s (±10 %)', e10.length >= 27 && e10.length <= 33, `${e10.length}`);
    ok('...at 4 Hz: 12 (±10 %)', e4.length >= 11 && e4.length <= 13, `${e4.length}`);
    ok(`...at the cap, ${meterHz} Hz: ${meterHz * 3} (±10 %)`,
       rFast.length >= meterHz * 2.7 && rFast.length <= meterHz * 3.3, `${rFast.length}`);
    ok('...as it moves on', e10.length > 1 && e10.every((x, k) => k === 0 || value(x) >= value(e10[k - 1])) &&
       value(e10.at(-1)) - value(e10[0]) > 2, `${value(e10[0])} to ${value(e10.at(-1))}`);
    await stopAll();
    await sleep(500);
    const after = t10.packets.length;
    await sleep(800);
    ok('stopped, its time values stop', t10.packets.length === after, `${t10.packets.length - after} more`);

    // ---- 4. What // reaches, and what it never does -------------------------------------------------------
    const b = await tcpClient();
    await ask(b, '/liveplay/alwaysReply', [I(1)]);
    j = await ask(b, '/liveplay/subscribe', [S('//')]);
    ok('// over TCP', j.status === 'ok', short(j));
    await quiet(b, 500, 5000);
    const snapshot = pushes(b);
    const seen = snapshot.map(x => x.address);
    const twice = seen.filter((x, k) => seen.indexOf(x) !== k);
    ok('its snapshot: every value, each once',
       snapshot.length > 50 && twice.length === 0 &&
       ['/liveplay/showmode', '/liveplay/version', '/liveplay/project/name', '/liveplay/cue/3/name', '/liveplay/master/gain']
         .every(x => seen.includes(x)),
       `${snapshot.length} values; twice: ${short(twice)}`);
    ok('...never a meter or a notification',
       !seen.some(x => x.startsWith('/liveplay/meter/') || x.startsWith('/liveplay/notify/')));

    const c = await udpClient();
    await ask(c, '/liveplay/alwaysReply', [I(1)]);
    j = await ask(c, '/liveplay/subscribe', [S('/liveplay/notify/*')]);
    ok('/liveplay/notify/* may be subscribed to', j.status === 'ok', short(j));
    const bFrom = b.packets.length, cFrom = c.packets.length;
    await rename('cue-2', 'Two again');
    r = await rest('/api/project/items', { method: 'POST', body: { item: cue('cue-4', 'Cue 4') } });
    ok('a cue is added', r.status === 200, short(r.body));
    await sleep(600);
    const bNew = pushes(b, bFrom), cNew = pushes(c, cFrom);
    ok('// is sent a change, a new cue\'s values and /liveplay/cuelist/changed',
       bNew.some(x => x.address === '/liveplay/cue/2/name' && value(x) === 'Two again') &&
       bNew.some(x => x.address === '/liveplay/cue/4/name' && value(x) === 'Cue 4') &&
       bNew.filter(x => x.address === '/liveplay/cuelist/changed').length === 1,
       short(bNew.map(x => x.address)));
    ok('...but no notification', !bNew.some(x => x.address.startsWith('/liveplay/notify/')));
    const updated = cNew.find(x => x.address === '/liveplay/notify/item_updated');
    let note = {};
    try { note = JSON.parse(value(updated)); } catch { /* not JSON */ }
    ok('/liveplay/notify/* is sent the notifications, each as its JSON',
       note.uuid === 'cue-2' && note.patch?.displayName === 'Two again' &&
       cNew.some(x => x.address === '/liveplay/notify/item_added'), short(cNew));
    ok('...and nothing else', cNew.every(x => x.address.startsWith('/liveplay/notify/')), short(cNew.map(x => x.address)));

    const bPlay = b.packets.length;
    await play('cue-1');
    await sleep(1000);
    await stopAll();
    await sleep(300);
    const bp = pushes(b, bPlay);
    ok('while a cue plays // is sent its time values, never a meter',
       bp.some(x => x.address === '/liveplay/cue/1/elapsed') && !bp.some(x => x.address.startsWith('/liveplay/meter/')),
       `${bp.length} messages`);

    // ---- 5. Refused, and unsubscribing --------------------------------------------------------------------
    j = await ask(a, '/liveplay/subscribe', [S('/liveplay/meter/*')]);
    ok('a meter subscription is later work (WP10)', j.status === 'error' && /WP10/.test(j.data?.message), short(j));
    j = await ask(a, '/liveplay/subscribe', [S('/nothing/here')]);
    ok('a pattern that reaches nothing is refused', j.status === 'error' && /reaches nothing/.test(j.data?.message), short(j));
    j = await ask(a, '/liveplay/subscribe', []);
    ok('...as is no pattern', j.status === 'error' && /takes a pattern/.test(j.data?.message), short(j));
    j = await ask(a, '/liveplay/subscribe', [S('//'), S('fast')]);
    ok('...and a rate that isn\'t a number', j.status === 'error', short(j));
    j = await ask(a, '/liveplay/subscribe', [S('//'), I(0)]);
    ok('...or isn\'t more than 0', j.status === 'error' && /more than 0/.test(j.data?.message), short(j));
    j = await ask(a, '/liveplay/unsubscribe', [S('/liveplay/never')]);
    ok('unsubscribing what it hasn\'t is refused', j.status === 'error' && /isn't subscribed/.test(j.data?.message), short(j));
    await ask(a, '/liveplay/subscribe', [S('/liveplay/showmode')]);
    await sleep(300);
    j = await ask(a, '/liveplay/unsubscribe', [S('/liveplay/showmode')]);
    ok('unsubscribing one pattern', j.status === 'ok' && j.data?.removed === 1, short(j));
    let aFrom = a.packets.length;
    await showmode(true);
    await sleep(400);
    ok('...its value is sent no more', on(a, '/liveplay/showmode', aFrom).length === 0);
    j = await ask(a, '/liveplay/unsubscribe', []);
    ok('unsubscribing all', j.status === 'ok' && j.data?.removed === 1, short(j));
    aFrom = a.packets.length;
    await rename('cue-1', 'Cue 1');
    await sleep(400);
    ok('...nothing is sent', pushes(a, aFrom).length === 0, short(pushes(a, aFrom)));

    // ---- 6. osc.maxPatternsPerClient ---------------------------------------------------------------------
    r = await H.patchOsc({ maxPatternsPerClient: 3 });
    ok('osc.maxPatternsPerClient 3 is saved', r.status === 200, short(r.body));
    const f = await udpClient();
    await ask(f, '/liveplay/alwaysReply', [I(1)]);
    let three = true;
    for (const p of ['/liveplay/showmode', '/liveplay/version', '/liveplay/locale'])
      three = three && (await ask(f, '/liveplay/subscribe', [S(p)])).status === 'ok';
    j = await ask(f, '/liveplay/subscribe', [S('/liveplay/project/name')]);
    ok('a client may hold osc.maxPatternsPerClient subscriptions, and no more',
       three && j.status === 'error' && /maxPatternsPerClient/.test(j.data?.message), short(j));
    ok('...as its status says', (await clientAt(f.port))?.subscriptions === 3);
    await H.patchOsc({ maxPatternsPerClient: 256 });
    j = await ask(f, '/liveplay/subscribe', [S('/liveplay/project/name')]);
    ok('...raised, applied at once', j.status === 'ok', short(j));

    // ---- 7. Bundles and booleans --------------------------------------------------------------------------
    const g = await udpClient();
    await ask(g, '/liveplay/alwaysReply', [I(1)]);
    j = await ask(g, '/liveplay/bundles', [I(1)]);
    ok('/liveplay/bundles 1', j.status === 'ok' && j.data?.bundles === true, short(j));
    await ask(g, '/liveplay/subscribe', [S('//')]);
    await quiet(g, 500, 5000);
    const gp = g.packets.filter(p => !p.msgs.some(x => x.address.startsWith('/liveplay/reply/')));
    const gm = gp.flatMap(p => p.msgs);
    ok('...what it is sent comes in bundles, none over 1400 bytes',
       gp.some(p => p.bundle) && gp.every(p => p.size <= 1400) && gp.every(p => p.bundle || p.msgs.length === 1),
       `${gm.length} values in ${gp.length} packets, the largest ${Math.max(...gp.map(p => p.size))} bytes`);
    ok('...every value, as // sends it unbundled', gm.length >= snapshot.length &&
       gm.some(x => x.address === '/liveplay/cue/4/name'), `${gm.length} against ${snapshot.length}`);

    const h = await udpClient();
    await ask(h, '/liveplay/alwaysReply', [I(1)]);
    await showmode(false);
    await sleep(300);
    j = await ask(h, '/liveplay/booleans', [S('tf')]);
    ok('/liveplay/booleans tf', j.status === 'ok' && j.data?.booleans === 'tf', short(j));
    await ask(h, '/liveplay/subscribe', [S('/liveplay/showmode')]);
    m = await waitFor(() => on(h, '/liveplay/showmode')[0]);
    ok('...a bool value is pushed as F', typeOf(m) === 'F', short(m));
    await showmode(true);
    m = await waitFor(() => on(h, '/liveplay/showmode')[1]);
    ok('...and T', typeOf(m) === 'T', short(m));
    const read = async () => {
      const at = h.packets.length;
      h.send('/liveplay/showmode');
      return waitFor(() => on(h, '/liveplay/showmode', at)[0]);
    };
    m = await read();
    ok('...a read is answered as T too', typeOf(m) === 'T', short(m));
    await ask(h, '/liveplay/booleans', [S('int')]);
    m = await read();
    ok('/liveplay/booleans int: as 1', typeOf(m) === 'i' && value(m) === 1, short(m));
    j = await ask(h, '/liveplay/booleans', [S('yes')]);
    ok('...anything else is refused', j.status === 'error' && /"tf"/.test(j.data?.message), short(j));
    await ask(h, '/liveplay/booleans', [S('tf')]);

    const st = await status();
    const sg = st.clients?.find(x => x.address === `127.0.0.1:${g.port}`);
    const sh = st.clients?.find(x => x.address === `127.0.0.1:${h.port}`);
    const sb = st.clients?.find(x => x.address === `127.0.0.1:${b.port}`);
    ok('/api/osc/status: each client\'s subscriptions, bundles and booleans',
       sg?.subscriptions === 1 && sg?.bundles === true && sg?.booleans === 'int' &&
       sh?.subscriptions === 1 && sh?.bundles === false && sh?.booleans === 'tf' && sb?.transport === 'tcp' &&
       sb?.subscriptions === 1, short([sg, sh, sb]));
    ok('...the watcher and the counters', st.watch?.watched > 0 && st.watch?.passes > 0 && st.watch?.known > 0 &&
       st.counters?.pushed > 0 && st.counters?.pushDropped === 0 && Array.isArray(st.destinations) &&
       st.destinations.length === 0, short({ watch: st.watch, counters: st.counters }));
    ok('...and the receive buffer the system gave OSC\'s UDP socket (1 MiB asked for)', st.udp?.receiveBuffer >= 65536,
       `${st.udp?.receiveBuffer} bytes`);

    h.send('/liveplay/disconnect');
    await sleep(300);
    m = await read();
    ok('/liveplay/disconnect resets booleans', typeOf(m) === 'i' && value(m) === 1, short(m));
    const hFrom = h.packets.length;
    await showmode(false);
    await sleep(400);
    ok('...and ends its subscriptions', on(h, '/liveplay/showmode', hFrom).length === 0 &&
       (await clientAt(h.port))?.subscriptions === 0);

    // ---- 8. The byte budget ------------------------------------------------------------------------------
    for (const x of [a, b, c, f, g, h, t10, t4, fast]) x.close();
    r = await rest('/api/project/document', { method: 'PUT', body: show(80) });
    ok('a show of 80 cues', r.status === 200, short(r.body));
    await sleep(1000);
    r = await H.patchOsc({ clientBytesPerSecond: 16384 });
    ok('osc.clientBytesPerSecond 16384 is saved', r.status === 200, short(r.body));
    const p = await udpClient();
    p.send('/liveplay/subscribe', [S('//')]);
    await quiet(p, 1500, 30000);
    const first = p.packets[0]?.at ?? 0;
    const bytes = p.packets.reduce((n, x) => n + x.size, 0);
    const second = p.packets.filter(x => x.at - first < 1000).reduce((n, x) => n + x.size, 0);
    const took = (p.packets.at(-1)?.at ?? 0) - first;
    const expected = (bytes - 4096) / 16384 * 1000;
    ok('osc.clientBytesPerSecond paces a big snapshot: a quarter second\'s bytes, then the rate',
       bytes > 40000 && second <= 4096 + 16384 + 1024,
       `${bytes} bytes in ${took.toFixed(0)} ms, ${second} in the first second`);
    ok('...taking as long as the rate says', took >= expected - 300 && took <= expected + 1500,
       `${took.toFixed(0)} ms, ${expected.toFixed(0)} expected`);
    p.close();
    await H.patchOsc({ clientBytesPerSecond: 262144 });

    // ---- 9. A TCP subscriber that stops reading ------------------------------------------------------------
    const slow = await tcpClient(), reader = await tcpClient();
    for (const x of [slow, reader]) x.send('/liveplay/subscribe', [S('/liveplay/notify/*')]);
    await sleep(300);
    slow.sock.pause();
    const big = 'x'.repeat(6000);
    let n = 0, renamed = true;
    const started = Date.now();
    while (Date.now() - started < 40000) {
      renamed = renamed && (await rename('cue-1', `${big}${n++}`)).status === 200;
      if (n % 25 === 0 && !(await clientAt(slow.port))) break;
    }
    ok('a TCP subscriber that stops reading is closed', renamed && !(await clientAt(slow.port)),
       `${n} changes of 6 KB in ${Date.now() - started} ms`);
    ok('...saying why', await H.eventually(() => /isn't reading what LivePlay sends it/.test(H.logsText(dataDir, logFile)), 3000));
    ok('...and one that reads is not', !!(await clientAt(reader.port)) &&
       on(reader, '/liveplay/notify/item_updated').length > 0, `${on(reader, '/liveplay/notify/item_updated').length} read`);
    await rename('cue-1', 'Cue 1');
    slow.close();
    reader.close();

    // ---- 10. Leases --------------------------------------------------------------------------------------
    r = await H.patchOsc({ leaseSeconds: 5 });
    ok('osc.leaseSeconds 5 is saved', r.status === 200, short(r.body));
    const l = await udpClient(), k = await udpClient();
    for (const x of [l, k]) x.send('/liveplay/subscribe', [S('/liveplay/showmode')]);
    await sleep(300);
    const keep = setInterval(() => k.send('/liveplay/ping'), 1500);
    await sleep(6500);
    const lFrom = l.packets.length, kFrom = k.packets.length;
    await showmode(true);
    await sleep(500);
    clearInterval(keep);
    ok('a UDP client\'s subscriptions end with its lease', !(await clientAt(l.port)) &&
       on(l, '/liveplay/showmode', lFrom).length === 0);
    ok('...one that keeps sending keeps them', on(k, '/liveplay/showmode', kFrom).length === 1);
    await H.patchOsc({ leaseSeconds: 30 });

    // ---- 11. The login -----------------------------------------------------------------------------------
    const password = 'osc-subscribe-pass-1';
    await rest('/api/users', { method: 'POST', body: { name: 'oscadmin', password, role: 'admin' } });
    r = await rest('/api/auth/login', { method: 'POST', body: { name: 'oscadmin', password } });
    H.session = r.body?.token;
    r = await rest('/api/tokens', { method: 'POST', body: { name: 'osc-subscribe', password } });
    const token = r.body?.token, tokenId = r.body?.id;
    ok('the login is on, and an API token issued', !!H.session && !!token, `HTTP ${r.status}`);
    const v = await udpClient();
    await ask(v, '/liveplay/alwaysReply', [I(1)]);
    j = await ask(v, '/liveplay/subscribe', [S('/liveplay/showmode')]);
    ok('with the login on, a client that hasn\'t connected may not subscribe', j.status === 'denied', short(j));
    await ask(v, '/liveplay/connect', [S(token)]);
    j = await ask(v, '/liveplay/subscribe', [S('/liveplay/showmode')]);
    m = await waitFor(() => on(v, '/liveplay/showmode')[0]);
    ok('...connected with an API token, it may', j.status === 'ok' && !!m, short(j));
    await rest(`/api/tokens/${encodeURIComponent(tokenId)}`, { method: 'DELETE' });
    await sleep(1600);
    const vFrom = v.packets.length;
    await showmode(false);
    await sleep(400);
    ok('its token revoked, it is sent nothing more (within a second)', on(v, '/liveplay/showmode', vFrom).length === 0 &&
       (await clientAt(v.port))?.subscriptions === 0, short(pushes(v, vFrom)));
    const text = H.logsText(dataDir, logFile);
    ok('...the log says why, and holds no token', /is sent nothing more: the API token it connected with is no longer valid/.test(text) &&
       !text.includes(token) && !text.includes(H.session));

    // ---- 12. The server quits ----------------------------------------------------------------------------
    await H.askToQuit(pid);
    await H.eventually(() => !H.isAlive(pid), 15000);
    ok('the server quits', !H.isAlive(pid));
    const fresh = H.crashLogs([dataDir, path.dirname(H.EXE)]).filter(x => !crashBefore.includes(x));
    ok('no crash log was written', fresh.length === 0, fresh.join(', '));
  } catch (err) {
    ok('the suite ran to the end', false, err?.stack ?? String(err));
  } finally {
    H.closeAll();
    if (pid && H.isAlive(pid)) { try { process.kill(pid); } catch { /* gone */ } }
    await sleep(300);
    if (H.failures) console.log(`server files kept in ${root}`);
    else { try { fs.rmSync(root, { recursive: true, force: true }); } catch { /* in use */ } }
  }
  console.log(H.failures ? `\n${H.failures} check(s) failed` : '\nAll checks passed');
  process.exit(H.failures ? 1 : 0);
})();

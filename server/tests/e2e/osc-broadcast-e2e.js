// The OSC interface's broadcast destinations (OSC WP8) in a real server, set in
// the settings (osc.destinations) and applied live:
//   * a destination added is sent what its patterns reach within one flush
//     (20 ms) of the settings' answer, each value once, from the OSC port; its
//     changes after; the log says it is sent to; /api/osc/status reports it;
//   * a destination unchanged by a save is sent nothing again; its options:
//     booleans tf (T and F), bundles (at most 1400 bytes), timeHz (4 by
//     default, 20 asked: 12 and 60 in 3 s, ±10 %); `//` never a notification,
//     a pattern naming them every one;
//   * disabled, it is sent nothing, and the log says so; enabled again, it is
//     sent everything again; removed, nothing;
//   * a destination at a UDP client's address is merged into it: a change both
//     reach is sent once; when the client's lease ends the destination sends
//     for itself;
//   * a host name ("localhost", IPv4 first) is looked up; one that can't be
//     found is reported, and the others go on;
//   * with UDP off destinations are still sent to, from a socket of their own;
//     with OSC off, nothing is, and turned on again they are sent everything.
//
// usage: node osc-broadcast-e2e.js <port> <serverExe>
//        (never 4480: that may be the live app). OSC uses <port>+10, on
//        127.0.0.1 only.
'use strict';
const fs    = require('fs');
const os    = require('os');
const path  = require('path');
const { performance } = require('perf_hooks');

const PORT = process.argv[2];
if (!PORT || PORT === '4480' || !process.argv[3]) {
  console.error('usage: node osc-broadcast-e2e.js <port other than 4480> <serverExe>');
  process.exit(2);
}
const H = require('./lib/osc-harness')({ port: PORT, exe: process.argv[3] });
const { ok, sleep, short, rest, S, pushes, on, waitFor, quiet } = H;
// Clients that keep every packet, with when it came (lib/osc-harness.js). A
// destination is one too: a socket the test listens on.
const listener = H.udpTimed;

const value = (m) => m?.args?.[0]?.value;
const typeOf = (m) => m?.args?.[0]?.type;

(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-osc-broadcast-'));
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
  const rename = (uuid, name) => rest(`/api/project/items/${uuid}`, { method: 'PATCH', body: { displayName: name } });
  const play = (uuid) => rest(`/api/project/items/${uuid}/play`, { method: 'POST' });
  const stopAll = () => rest('/api/transport/stop_all', { method: 'POST', body: { fade_ms: 0 } });
  const showmode = (on) => rest('/api/ui/showmode', { method: 'POST', body: { enabled: on } });
  const status = async () => (await rest('/api/osc/status')).body?.status || {};
  const destination = async (name) => (await status()).destinations?.find(d => d.name === name);
  const dest = (name, port, extra = {}) => ({ name, host: '127.0.0.1', port, ...extra });
  const setDestinations = (list) => H.patchOsc({ destinations: list });
  const log = () => H.logsText(dataDir, logFile);

  try {
    pid = await H.startServer(dataDir, logFile);
    ok('the server answers', await H.eventually(async () => {
      try { return (await fetch(H.BASE + '/api/health', { signal: AbortSignal.timeout(5000) })).ok; } catch { return false; }
    }, 10000));
    let r = await H.patchOsc({ enabled: true, port: H.OSC1 });
    ok('OSC is on', r.status === 200, short(r.body));
    r = await rest('/api/project/document', { method: 'PUT', body: {
      name: 'osc-broadcast', version: '2.6.0', busSchema: 2, folderPath: showDir.replace(/\\/g, '/'),
      settings: { indexDisplayStart: 1 }, items: [cue('cue-1', 'Cue 1'), cue('cue-2', 'Cue 2'), cue('cue-3', 'Cue 3')],
    } });
    ok('a show is accepted', r.status === 200, `HTTP ${r.status} ${short(r.body)}`);
    await showmode(false);
    await sleep(800);

    // A subscriber, so the values are known before a destination is added.
    const sub = await H.udpTimed();
    sub.send('/liveplay/subscribe', [S('//')]);
    await quiet(sub, 500, 5000);

    // ---- 1. Added in Settings ----------------------------------------------------------------------------
    const desk = await listener();
    const deskSpec = dest('Desk', desk.port, { patterns: ['/liveplay/showmode', '/liveplay/cue/*/name'] });
    r = await setDestinations([deskSpec]);
    const answered = performance.now();
    ok('a destination is saved, and applied live', r.status === 200 && r.body?.appliedLive?.includes('osc'), short(r.body));
    const first = await waitFor(() => desk.packets[0]);
    ok('...it is sent what it reaches within one flush (20 ms) of the answer', first && first.at - answered <= 25,
       first ? `${(first.at - answered).toFixed(1)} ms` : 'nothing');
    await sleep(300);
    const got = pushes(desk).map(m => m.address);
    ok('...everything its patterns reach, each once',
       ['/liveplay/showmode', '/liveplay/cue/1/name', '/liveplay/cue/2/name', '/liveplay/cue/3/name'].every(a => got.includes(a)) &&
       got.every((a, k) => got.indexOf(a) === k) &&
       got.every(a => a === '/liveplay/showmode' || /^\/liveplay\/cue\/[^/]+\/name$/.test(a)), short(got));
    ok('...from the OSC port', desk.packets.every(p => p.from === H.OSC1), short(desk.packets.map(p => p.from)));
    let d = await destination('Desk');
    ok('/api/osc/status reports it', d?.enabled === true && d?.address === `127.0.0.1:${desk.port}` && d?.error === null &&
       d?.pushed === got.length && d?.waiting === 0 && d?.mergedWith === null, short(d));
    ok('...and the log says it is sent to', await H.eventually(() => log().includes(`OSC: sending to 'Desk' (127.0.0.1:${desk.port};`), 3000));

    let from = desk.packets.length;
    await rename('cue-2', 'Two again');
    await showmode(true);
    await sleep(400);
    ok('a change is sent to it, once', on(desk, '/liveplay/cue/2/name', from).map(value).join() === 'Two again' &&
       on(desk, '/liveplay/showmode', from).map(value).join() === '1', short(pushes(desk, from)));

    // ---- 2. Its options -----------------------------------------------------------------------------------
    const wall = await listener(), clock = await listener(), notes = await listener();
    from = desk.packets.length;
    r = await setDestinations([
      deskSpec,
      dest('Wall', wall.port, { booleans: 'tf', bundles: true, timeHz: 20 }),
      dest('Clock', clock.port, { patterns: ['/liveplay/cue/1/elapsed'] }),
      dest('Notes', notes.port, { patterns: ['/liveplay/notify/*'] }),
    ]);
    ok('three more destinations are saved', r.status === 200, short(r.body));
    await quiet(wall, 500, 5000);
    ok('one the save didn\'t change is sent nothing again', pushes(desk, from).length === 0, short(pushes(desk, from)));
    const wm = pushes(wall);
    ok('booleans tf: on and off as T and F', on(wall, '/liveplay/showmode').map(typeOf).join() === 'T', short(on(wall, '/liveplay/showmode')));
    ok('bundles: in bundles of at most 1400 bytes', wall.packets.some(p => p.bundle) &&
       wall.packets.every(p => p.size <= 1400 && (p.bundle || p.msgs.length === 1)),
       `${wm.length} values in ${wall.packets.length} packets`);
    ok('no patterns: //, which reaches every value but never a notification or a meter', wm.length > 50 &&
       !wm.some(m => m.address.startsWith('/liveplay/notify/') || m.address.startsWith('/liveplay/meter/')));

    from = notes.packets.length;
    await rename('cue-3', 'Three again');
    await sleep(400);
    const note = on(notes, '/liveplay/notify/item_updated', from)[0];
    ok('a destination naming the notifications is sent them', note && JSON.parse(value(note)).uuid === 'cue-3' &&
       pushes(notes, from).every(m => m.address.startsWith('/liveplay/notify/')), short(pushes(notes, from)));

    r = await play('cue-1');
    await sleep(700);
    const start = performance.now();
    await sleep(3000);
    const within = (c) => c.packets.filter(p => p.at >= start && p.at < start + 3000).flatMap(p => p.msgs)
      .filter(m => m.address === '/liveplay/cue/1/elapsed');
    const c4 = within(clock), w20 = within(wall);
    ok('a destination\'s time values at 4 Hz by default: 12 in 3 s (±10 %)', c4.length >= 11 && c4.length <= 13, `${c4.length}`);
    ok('...at its timeHz (20): 60 (±10 %)', w20.length >= 54 && w20.length <= 66, `${w20.length}`);
    await stopAll();
    await sleep(300);

    // ---- 3. Disabled, enabled, removed ----------------------------------------------------------------------
    const others = [dest('Wall', wall.port, { booleans: 'tf', bundles: true, timeHz: 20 })];
    r = await setDestinations([{ ...deskSpec, enabled: false }, ...others]);
    ok('Desk disabled', r.status === 200, short(r.body));
    d = await destination('Desk');
    ok('...its status says so, with no address', d?.enabled === false && d?.address === null, short(d));
    ok('...and the log', await H.eventually(() => log().includes(`OSC: no longer sending to 'Desk' (127.0.0.1:${desk.port};`), 3000));
    from = desk.packets.length;
    await rename('cue-1', 'One again');
    await sleep(400);
    ok('...and it is sent nothing', desk.packets.length === from, short(pushes(desk, from)));
    r = await setDestinations([deskSpec, ...others]);
    await sleep(400);
    const again = pushes(desk, from).map(m => m.address);
    ok('enabled again, it is sent everything again', again.includes('/liveplay/showmode') &&
       on(desk, '/liveplay/cue/1/name', from).map(value).join() === 'One again', short(again));
    r = await setDestinations([]);
    ok('every destination removed', r.status === 200 && (await status()).destinations?.length === 0);
    from = desk.packets.length;
    const fromWall = wall.packets.length;
    await rename('cue-1', 'Cue 1');
    await sleep(400);
    ok('...and nothing is sent to them', desk.packets.length === from && wall.packets.length === fromWall);

    // ---- 4. At a client's address: merged ---------------------------------------------------------------------
    r = await H.patchOsc({ leaseSeconds: 5 });
    const both = await listener();
    r = await setDestinations([dest('Both', both.port, { patterns: ['/liveplay/cue/*/name'] })]);
    await sleep(300);
    both.send('/liveplay/subscribe', [S('/liveplay/cue/1/name')]);
    await sleep(300);
    const client = (await status()).clients?.find(c => c.address === `127.0.0.1:${both.port}`);
    d = await destination('Both');
    ok('a destination at a UDP client\'s address is sent through it', client && d?.mergedWith === client.id, short({ client: client?.id, d }));
    from = both.packets.length;
    await rename('cue-1', 'Merged');
    await rename('cue-2', 'Merged two');
    await sleep(400);
    ok('...a change both reach is sent once', on(both, '/liveplay/cue/1/name', from).map(value).join() === 'Merged', short(pushes(both, from)));
    ok('...and one only the destination reaches, once', on(both, '/liveplay/cue/2/name', from).map(value).join() === 'Merged two');
    await sleep(6500);
    d = await destination('Both');
    ok('when the client\'s lease ends the destination sends for itself',
       !(await status()).clients?.some(c => c.address === `127.0.0.1:${both.port}`) && d?.mergedWith === null, short(d));
    from = both.packets.length;
    await rename('cue-1', 'Alone');
    await sleep(400);
    ok('...a change once', on(both, '/liveplay/cue/1/name', from).map(value).join() === 'Alone', short(pushes(both, from)));
    await H.patchOsc({ leaseSeconds: 30 });

    // ---- 5. Host names -------------------------------------------------------------------------------------------
    const named = await listener();
    r = await setDestinations([
      dest('Named', named.port, { host: 'localhost', patterns: ['/liveplay/showmode'] }),
      dest('Lost', 9, { host: 'no-such-host.invalid', patterns: ['/liveplay/showmode'] }),
    ]);
    ok('a destination named by host', r.status === 200, short(r.body));
    const n = await waitFor(() => on(named, '/liveplay/showmode')[0], 5000);
    ok('...is looked up, IPv4 first, and sent to', !!n && (await destination('Named'))?.address === `127.0.0.1:${named.port}`,
       short(await destination('Named')));
    ok('one that can\'t be found is reported, with no address', await H.eventually(async () => {
      const lost = await destination('Lost');
      return lost?.address === null && /can't be found/.test(lost?.error ?? '');
    }, 15000), short(await destination('Lost')));
    from = named.packets.length;
    await showmode(false);
    await sleep(400);
    ok('...and the others go on', on(named, '/liveplay/showmode', from).map(value).join() === '0');

    // ---- 6. UDP off, OSC off ------------------------------------------------------------------------------------
    r = await H.patchOsc({ udp: false });
    ok('UDP off', r.status === 200 && (await status()).udp?.listening === false, short((await status()).udp));
    from = named.packets.length;
    await showmode(true);
    await sleep(400);
    const offUdp = named.packets.slice(from);
    ok('...destinations are still sent to, from a socket of their own',
       offUdp.length === 1 && offUdp[0].from !== H.OSC1 && on(named, '/liveplay/showmode', from).map(value).join() === '1',
       short(offUdp.map(p => ({ from: p.from, msgs: p.msgs }))));
    r = await H.patchOsc({ udp: true });
    r = await H.patchOsc({ enabled: false });
    ok('OSC off', r.status === 200, short(r.body));
    from = named.packets.length;
    await showmode(false);
    await sleep(400);
    ok('...nothing is sent', named.packets.length === from);
    ok('...the settings\' destinations are still listed, with no address',
       (await status()).destinations?.length === 2 && (await destination('Named'))?.address === null, short((await status()).destinations));
    r = await H.patchOsc({ enabled: true });
    const back = await waitFor(() => on(named, '/liveplay/showmode', from)[0], 5000);
    ok('on again, a destination is sent everything again', value(back) === 0, short(back));

    // ---- 7. The server quits ------------------------------------------------------------------------------------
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

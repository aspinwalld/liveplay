// The OSC interface's commands (OSC WP6) in a real server, over UDP and TCP:
//   * the address map: an address it doesn't have, a cart named without its
//     page, arguments that are wrong, a leaf and a query (WP7), the addresses
//     later work answers, what only LivePlay sends; a reply sent back to it
//     is dropped, never answered;
//   * a trigger's release (0, F) is ignored; "ok" only after
//     /liveplay/alwaysReply 1;
//   * cue numbers as the show displays them (indexDisplayStart), into
//     groups, and selected, next and current; the API's status in an error;
//   * patterns (D-12): a single-target verb refuses more than one target and
//     fires nothing; one command over many targets, each once; a pattern that
//     matches nothing, several commands, or commands and reads, is refused;
//     a pattern's failures are listed;
//   * the read role may read, not act; with the login on a client acts only
//     after /liveplay/connect, as its token;
//   * the tunnel: a request as given, its answer whole; the deny-list; a
//     route that doesn't exist; an answer too big for UDP, whole over TCP.
//
// usage: node osc-commands-e2e.js <port> <serverExe>
//        (never 4480: that may be the live app). OSC uses <port>+10, on
//        127.0.0.1 only.
'use strict';
const fs   = require('fs');
const os   = require('os');
const path = require('path');

const PORT = process.argv[2];
if (!PORT || PORT === '4480' || !process.argv[3]) {
  console.error('usage: node osc-commands-e2e.js <port other than 4480> <serverExe>');
  process.exit(2);
}
const H = require('./lib/osc-harness')({ port: PORT, exe: process.argv[3] });
const { ok, sleep, short, rest, reply, S, F, I, OSC } = H;

(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-osc-commands-'));
  const dataDir = path.join(root, 'data');
  const showDir = path.join(root, 'show');
  for (const d of [dataDir, showDir]) fs.mkdirSync(d);
  const logFile = path.join(root, 'server.log');
  const wav = path.join(showDir, 'silence.wav');
  H.writeWav(wav, 30);
  const crashBefore = H.crashLogs([dataDir, path.dirname(H.EXE)]);
  let pid = 0;

  // Where a cue is: "playing", "paused", "fading_out"…, or undefined.
  const transportOf = async (uuid) => (await H.summary()).playing?.find(p => p.itemUuid === uuid)?.transport;
  const playing = async () => ((await H.summary()).playing || []).map(p => p.itemUuid).sort();
  const selection = async () => (await rest('/api/selection')).body?.itemUuid ?? '';
  const stopAll = () => rest('/api/transport/stop_all', { method: 'POST', body: { fade_ms: 0 } });

  try {
    pid = await H.startServer(dataDir, logFile);
    ok('the server answers', await H.eventually(async () => {
      try { return (await fetch(H.BASE + '/api/health', { signal: AbortSignal.timeout(5000) })).ok; } catch { return false; }
    }, 10000));
    let r = await H.patchOsc({ enabled: true, port: H.OSC1 });
    ok('OSC is on', r.status === 200, short(r.body));

    // ---- A show: cues 1 to 3, and group 4 holding cue 4.1 (it counts from 1) ----
    const cue = (uuid, name) => ({
      uuid, type: 'audio', displayName: name, mediaServerPath: wav.replace(/\\/g, '/'),
      endBehavior: { action: 'nothing' }, duckingBehavior: { mode: 'no-ducking' },
    });
    r = await rest('/api/project/document', { method: 'PUT', body: {
      name: 'osc-commands', version: '2.6.0', busSchema: 2, folderPath: showDir.replace(/\\/g, '/'),
      settings: { indexDisplayStart: 1 },
      items: [cue('cue-1', 'One'), cue('cue-2', 'Two'), cue('cue-3', 'Three'),
              { uuid: 'grp-4', type: 'group', displayName: 'Four', children: [cue('cue-41', 'Four one')] }],
    } });
    ok('a show is accepted', r.status === 200, `HTTP ${r.status} ${short(r.body)}`);
    await sleep(800);

    const a = await H.udp();
    let m, j;
    const ask = async (address, args = []) => { m = await a.ask(address, args); j = m ? reply(m) : {}; return j; };
    const silent = async (address, args = [], ms = 500) => { a.drain(); a.send(address, args); return (await a.collect(ms)).length === 0; };

    // ---- 1. What isn't a command ---------------------------------------------------------
    await ask('/liveplay/nope');
    ok('an address LivePlay lacks: an error on /liveplay/reply/…',
       m?.address === '/liveplay/reply/nope' && j.status === 'error' && /no OSC address \/liveplay\/nope/.test(j.data?.message),
       m && m.args[0]?.value);
    await ask('/liveplay/cart/5/play');
    ok('a cart without its page: the error names the three forms',
       j.status === 'error' && /cart\/<page>\.<cart>/.test(j.data?.message) && /cart\/page\//.test(j.data?.message) &&
       /cart\/slot\//.test(j.data?.message), short(j));
    await ask('/liveplay/cue/1/seek');
    ok('a value address without its value', j.status === 'error' && /takes a number/.test(j.data?.message), short(j));
    await ask('/liveplay/stop_all', [S('fadee'), F(1)]);
    ok('a keyed parameter it doesn\'t take, named', j.status === 'error' && /"fadee"/.test(j.data?.message), short(j));
    await ask('/liveplay/stop_all', [S('fade'), F(-2)]);
    ok('a negative fade', j.status === 'error' && /0 or more/.test(j.data?.message), short(j));
    m = await a.ask('/liveplay/cue/1/transport');
    ok('a leaf answers its value on its own address (WP7)',
       m?.address === '/liveplay/cue/1/transport' && m.args[0]?.value === 'stopped', m && JSON.stringify(m.args));
    await ask('/liveplay/state');
    ok('...and a query on /liveplay/reply/… (WP7)', m?.address === '/liveplay/reply/state' && j.status === 'ok' &&
       j.data?.project?.name === 'osc-commands', short(j));
    await ask('/liveplay/subscribe', [S('/liveplay/meter/*')]);
    ok('...and a meter subscription (WP10)', j.status === 'error' && /WP10/.test(j.data?.message), short(j));
    await ask('/liveplay/pong');
    ok('what only LivePlay sends is refused', j.status === 'error' && /LivePlay sends \/liveplay\/pong/.test(j.data?.message), short(j));
    ok('a reply sent to LivePlay is dropped, never answered (no loop between two servers)',
       await silent('/liveplay/reply/cue/1/play', [S('{}')]));

    // ---- 2. Releases and alwaysReply ---------------------------------------------------------
    ok('a release (0) is ignored: no answer…', await silent('/liveplay/cue/1/play', [I(0)]));
    ok('…and nothing plays', (await playing()).length === 0, short(await playing()));
    ok('F is a release too', await silent('/liveplay/cue/1/play', [{ type: 'F' }]) && (await playing()).length === 0);
    ok('a command that works says nothing by default', await silent('/liveplay/cue/2/select'));
    ok('...though it ran', await selection() === 'cue-2', await selection());
    await ask('/liveplay/alwaysReply', [I(1)]);
    ok('/liveplay/alwaysReply 1 answers ok', j.status === 'ok' && j.data?.alwaysReply === true, short(j));
    await ask('/liveplay/cue/3/select');
    ok('...then a command answers ok, with the API\'s answer',
       m?.address === '/liveplay/reply/cue/3/select' && j.status === 'ok' && j.data?.itemUuid === 'cue-3', short(j));
    ok('alwaysReply takes on/off as words', await silent('/liveplay/alwaysReply', [S('off')]) &&
       await silent('/liveplay/selection/clear'));
    await ask('/liveplay/alwaysReply', [S('on')]);

    // ---- 3. Cues by number, word and uuid ---------------------------------------------------------
    await ask('/liveplay/cue/1/play');
    ok('cue 1 (the show counts from 1) plays', j.status === 'ok' && await transportOf('cue-1') === 'playing', short(j));
    await ask('/liveplay/cue/current/pause');
    ok('current pauses it', j.status === 'ok' && await transportOf('cue-1') === 'paused', short(j));
    await ask('/liveplay/cue/1/resume');
    ok('...and it resumes', j.status === 'ok' && await transportOf('cue-1') === 'playing');
    await ask('/liveplay/cue/1/seek', [F(12)]);
    await sleep(200);
    const at = (await H.summary()).playing?.find(p => p.itemUuid === 'cue-1')?.elapsedSec;
    ok('seek 12 s', j.status === 'ok' && at >= 11.5 && at < 14, `${at}`);
    await ask('/liveplay/cue/1/gain', [F(-6)]);
    const cueId = (await H.summary()).playing?.find(p => p.itemUuid === 'cue-1')?.cueId;
    const one = (await rest(`/api/cues/${encodeURIComponent(cueId)}`)).body;
    ok('gain -6 dB', j.status === 'ok' && one?.gain_db === -6, `${cueId} ${short(one)}`);
    await ask('/liveplay/cue/1/stop', [S('fade'), F(0)]);
    await sleep(150);
    ok('stop, fade 0', j.status === 'ok' && (await playing()).length === 0, short(await playing()));
    await ask('/liveplay/cue/4.1/play');
    ok('cue 4.1, inside group 4', j.status === 'ok' && await transportOf('cue-41') === 'playing', short(j));
    await ask('/liveplay/cue_id/cue-3/play');
    ok('a cue by uuid', j.status === 'ok' && await transportOf('cue-3') === 'playing');
    await ask('/liveplay/stop_current/cut');
    await sleep(150);
    ok('Stop Current stops the one fired last', !(await transportOf('cue-3')) && await transportOf('cue-41') === 'playing',
       short(await playing()));
    await stopAll();
    await ask('/liveplay/cue/2/arm');
    ok('arm cue 2: it is up next', j.status === 'ok' && (await H.summary()).next?.itemUuid === 'cue-2', short(j));
    await ask('/liveplay/go');
    ok('GO plays it', j.status === 'ok' && j.data?.uuid === 'cue-2' && await transportOf('cue-2') === 'playing', short(j));
    await stopAll();
    await ask('/liveplay/cue/2/select');
    await ask('/liveplay/cue/selected/play');
    ok('selected plays the selection', j.status === 'ok' && await transportOf('cue-2') === 'playing', short(j));
    await stopAll();
    await ask('/liveplay/cue/9/play');
    ok('a cue the show doesn\'t have: the API\'s words and status',
       j.status === 'error' && j.data?.http === 404 && /no item/.test(j.data?.message), short(j));
    await ask('/liveplay/cue/0/play');
    ok('cue 0 in a show that counts from 1: refused before the API',
       j.status === 'error' && /numbers its cues from 1/.test(j.data?.message) && j.data?.http === undefined, short(j));
    await ask('/liveplay/cue_id/no-such/arm');
    ok('arming a uuid the show hasn\'t', j.status === 'error' && /no cue no-such/.test(j.data?.message), short(j));

    // ---- 4. Patterns -------------------------------------------------------------------------------------
    await ask('/liveplay/cue/*/play');
    ok('play takes one target: a pattern matching several is refused, naming the count (D-12)',
       m?.address === '/liveplay/reply/cue/*/play' && j.status === 'error' && /matches 5 targets, and play takes one/.test(j.data?.message),
       short(j));
    ok('...and nothing played', (await playing()).length === 0);
    await ask('/liveplay/cue/[12]/play');
    ok('…two cues are still too many', j.status === 'error' && /matches 2 targets/.test(j.data?.message), short(j));
    await ask('/liveplay/cue/3/arm');
    await ask('/liveplay/cue/{3,next}/play');
    ok('a pattern reaching one cue by two spellings (3, and next, armed to 3) plays it once',
       j.status === 'ok' && j.data?.targets === undefined && await transportOf('cue-3') === 'playing', short(j));
    await stopAll();
    await rest('/api/project/items/cue-1/play', { method: 'POST', body: {} });
    await rest('/api/project/items/cue-2/play', { method: 'POST', body: {} });
    await sleep(200);
    await ask('/liveplay/cue/[12]/stop/cut');
    await sleep(150);
    ok('stop takes many: cues 1 and 2 stop, each once; ok names the count',
       j.status === 'ok' && j.data?.targets === 2 && (await playing()).length === 0, short(j));
    await rest('/api/project/items/cue-1/play', { method: 'POST', body: {} });
    await sleep(200);
    await ask('/liveplay/cue/*/pause');
    ok('a pattern\'s failures are listed with their targets (a group has no transport of its own)',
       j.status === 'error' && /^1 of 5 failed: cue 4: /.test(j.data?.message) && await transportOf('cue-1') === 'paused',
       short(j));
    await stopAll();
    await ask('/liveplay/cue/7*/stop');
    ok('a pattern that matches nothing in the show', j.status === 'error' && /matches nothing in this show/.test(j.data?.message), short(j));
    await ask('/liveplay/stop_*');
    ok('a pattern over more than one command is refused', j.status === 'error' && /more than one command/.test(j.data?.message), short(j));
    await ask('/liveplay/cue/1/*');
    ok('...and one over commands and reads', j.status === 'error' && /commands and values to read/.test(j.data?.message), short(j));
    await ask('/liveplay/p?ng');
    ok('the session isn\'t reached by a pattern', j.status === 'error' && /no address a pattern can reach/.test(j.data?.message), short(j));
    await ask('/liveplay/cue/[1');
    ok('a pattern that can\'t match anything', j.status === 'error' && /can't match anything/.test(j.data?.message), short(j));
    // The master bus by its number and its role at once, when it has a number.
    const master = ((await H.summary()).buses || []).find(b => b.master);
    const both = master?.number != null ? `{${master.number},master}` : 'master';
    await ask(`/liveplay/bus/${both}/mute/toggle`);
    const muted = ((await H.summary()).buses || []).find(b => b.master)?.mute;
    ok(`a bus reached by two spellings toggles once (${both})`, j.status === 'ok' && j.data?.targets === undefined &&
       typeof muted === 'boolean' && muted === !master?.mute, `${short(j)} ${master?.mute} -> ${muted}`);
    await ask('/liveplay/bus/master/mute/toggle');

    // ---- 5. Carts -----------------------------------------------------------------------------------------------
    await ask('/liveplay/cart/1.1/bind', [S('2')]);
    const cartOf = async (slot) => ((await H.summary()).cart || []).find(c => c.slot === slot)?.itemUuid;
    ok('bind cue 2 to cart 1.1', j.status === 'ok' && await cartOf(0) === 'cue-2', short(j));
    await ask('/liveplay/cart/1.1/play');
    ok('cart 1.1 plays it', j.status === 'ok' && await transportOf('cue-2') === 'playing', short(j));
    await ask('/liveplay/cart/page/1/1/stop/cut');
    await sleep(150);
    ok('...the page form cuts it', j.status === 'ok' && !(await transportOf('cue-2')), short(j));
    await ask('/liveplay/cart/1.2/play');
    ok('an empty cart: the API\'s words and status', j.status === 'error' && j.data?.http === 404, short(j));
    await ask('/liveplay/cart/slot/0/clear');
    ok('the slot form clears it', j.status === 'ok' && !(await cartOf(0)), short(j));

    // ---- 6. The read role -----------------------------------------------------------------------------------------
    r = await H.patchOsc({ allow: [{ cidr: '127.0.0.1/32', role: 'read' }] });
    ok('the allow-list makes this computer read-only', r.status === 200, short(r.body));
    await ask('/liveplay/go');
    ok('a read client may not GO', j.status === 'denied' && /may only read/.test(j.data?.message), short(j));
    await ask('/liveplay/cue/*/stop');
    ok('...nor stop by pattern', j.status === 'denied', short(j));
    await ask('/liveplay/cue/1/name', [S('renamed')]);
    ok('...nor write a leaf', j.status === 'denied', short(j));
    m = await a.ask('/liveplay/cue/1/name');
    ok('...but may read one', m?.address === '/liveplay/cue/1/name' && m.args[0]?.value === 'One', m && JSON.stringify(m.args));
    await ask('/liveplay/cue/*/name', [S('renamed')]);
    ok('...or write by pattern', j.status === 'denied', short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/state/summary')]);
    ok('...but may GET through the tunnel', m?.address === '/liveplay/reply/api' && j.status === 'ok' && j.data?.http === 200, short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/transport/go')]);
    ok('...not a GET that acts', j.status === 'denied' && /changes something/.test(j.data?.message), short(j));
    ok('...and nothing played', (await playing()).length === 0);
    m = await a.ask('/liveplay/ping');
    ok('...and may ping', m?.address === '/liveplay/pong');
    r = await H.patchOsc({ allow: [] });

    // ---- 7. The tunnel ------------------------------------------------------------------------------------------------
    await ask('/liveplay/api', [S('post'), S('/api/selection'), S('{"itemUuid":"cue-1"}')]);
    ok('the tunnel: a request as given, answered whole',
       j.address === '/liveplay/api' && j.status === 'ok' && j.data?.http === 200 && j.data?.body?.itemUuid === 'cue-1' &&
       await selection() === 'cue-1', short(j));
    // The tunnel's answer is what was asked for: sent with alwaysReply off too.
    await silent('/liveplay/alwaysReply', [I(0)]);
    await ask('/liveplay/api', [S('GET'), S('/api/state/summary')]);
    ok('with alwaysReply off, the tunnel still answers', j.status === 'ok' && j.data?.http === 200, short(j));
    await ask('/liveplay/alwaysReply', [I(1)]);
    ok('...and alwaysReply goes back on', j.status === 'ok' && j.data?.alwaysReply === true, short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/buses/no-such')]);
    ok('an API refusal comes back as the API gave it', j.status === 'error' && j.data?.http === 404, short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/fs/list')]);
    ok('the deny-list (here: the file system)', j.status === 'error' && /isn't reachable over OSC/.test(j.data?.message), short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/osc/status')]);
    ok('...and the OSC interface\'s own routes', j.status === 'error' && /own routes/.test(j.data?.message), short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/nothing/here')]);
    ok('a route the API doesn\'t have is never tried', j.status === 'error' && /has no route/.test(j.data?.message), short(j));
    await ask('/liveplay/api', [S('POST'), S('/api/selection'), S('{itemUuid')]);
    ok('a body that isn\'t JSON', j.status === 'error' && /isn't JSON/.test(j.data?.message), short(j));
    await ask('/liveplay/api', [S('GET')]);
    ok('a tunnel message without its path', j.status === 'error' && /,ss or ,sss/.test(j.data?.message), short(j));
    const big = `/api/waveform_path?path=${encodeURIComponent(wav.replace(/\\/g, '/'))}&buckets=4000`;
    await ask('/liveplay/api', [S('GET'), S(big)]);
    ok('an answer too big for UDP says to ask over TCP', j.status === 'error' && /ask over TCP/.test(j.data?.message), short(j));
    const t = await H.tcp();
    m = await t.ask('/liveplay/api', [S('GET'), S(big)]);
    j = m ? reply(m) : {};
    const direct = await rest(big);
    ok('...and over TCP it arrives whole, as REST answers it',
       j.status === 'ok' && JSON.stringify(j.data?.body) === JSON.stringify(direct.body) && m.args[0].value.length > 8192,
       `${m?.args[0]?.value.length} bytes`);

    // ---- 8. The login ---------------------------------------------------------------------------------------------------
    const password = 'osc-commands-pass-1';
    r = await rest('/api/users', { method: 'POST', body: { name: 'oscadmin', password, role: 'admin' } });
    r = await rest('/api/auth/login', { method: 'POST', body: { name: 'oscadmin', password } });
    H.session = r.body?.token;
    r = await rest('/api/tokens', { method: 'POST', body: { name: 'osc-commands', password } });
    const token = r.body?.token, tokenId = r.body?.id;
    ok('the login is on, and an API token issued', !!H.session && !!token, `HTTP ${r.status}`);
    await ask('/liveplay/cue/1/play');
    ok('a client that hasn\'t connected is denied a command', j.status === 'denied' && /\/liveplay\/connect/.test(j.data?.message), short(j));
    await ask('/liveplay/cue/*/stop');
    ok('...and a pattern, before the show is read', j.status === 'denied', short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/state/summary')]);
    ok('...and the tunnel', j.status === 'denied', short(j));
    ok('...and nothing played', (await playing()).length === 0);
    await ask('/liveplay/connect', [S(token)]);
    await ask('/liveplay/cue/1/play');
    ok('connected with an API token, its commands run', j.status === 'ok' && await transportOf('cue-1') === 'playing', short(j));
    await ask('/liveplay/api', [S('GET'), S('/api/auth/me')]);
    const me = j.data?.body?.user;
    ok('...as that token, not the plugin\'s own ("OSC"): the tunnel\'s /api/auth/me', j.status === 'ok' &&
       me?.kind === 'token' && me?.name !== 'OSC', short(me));
    await rest(`/api/tokens/${encodeURIComponent(tokenId)}`, { method: 'DELETE' });
    await ask('/liveplay/stop_all/cut');
    ok('its token revoked, it is denied at once', j.status === 'denied' && /no longer valid/.test(j.data?.message), short(j));
    await stopAll();

    // ---- 9. The server quits ------------------------------------------------------------------------------------------
    const text = H.logsText(dataDir, logFile);
    ok('no token, nor the sign-in, is in the log', !text.includes(token) && !text.includes(H.session));
    await H.askToQuit(pid);
    await H.eventually(() => !H.isAlive(pid), 15000);
    ok('the server quits', !H.isAlive(pid));
    const fresh = H.crashLogs([dataDir, path.dirname(H.EXE)]).filter(f => !crashBefore.includes(f));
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

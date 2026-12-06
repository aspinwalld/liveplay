// OSC parity (OSC WP6), walking docs-site/public/api/osc.json in a real server:
//   * every command address (each trigger and value address, in each of its
//     forms: /liveplay/cue/2/… and /liveplay/cue_id/<uuid>/…, the three cart
//     forms, a bus by number and by id) is sent over OSC, and the request its
//     covers name is sent over REST (or the WebSocket) from the same starting
//     state; the two must succeed or fail alike and leave the show, the
//     transport, the mixer and the master in the same state;
//   * every route osc.json leaves to the tunnel (and the internal ones, which
//     stay reachable through it) is sent through /liveplay/api and straight
//     to REST: the same status, and the same body where the answer is data;
//   * every route osc.json excludes is refused by the tunnel without a
//     request.
// An address or route the map gains without a recipe here fails the suite.
//
// usage: node osc-parity-e2e.js <port> <serverExe>
//        (never 4480: that may be the live app). OSC uses <port>+10, on
//        127.0.0.1 only.
'use strict';
const fs   = require('fs');
const os   = require('os');
const path = require('path');

const PORT = process.argv[2];
if (!PORT || PORT === '4480' || !process.argv[3]) {
  console.error('usage: node osc-parity-e2e.js <port other than 4480> <serverExe>');
  process.exit(2);
}
const H = require('./lib/osc-harness')({ port: PORT, exe: process.argv[3] });
const { ok, sleep, short, rest, reply, S, F, I } = H;
const MAP = JSON.parse(fs.readFileSync(path.join(__dirname, '../../../docs-site/public/api/osc.json'), 'utf8'));

// Every address with its mirrored forms expanded, as the server does it.
function expanded() {
  const out = [];
  for (const a of MAP.addresses) {
    out.push({ ...a, form: null });
    for (const [key, mirrors] of Object.entries(MAP.forms)) {
      if (!a.address.startsWith(key + '/')) continue;
      for (const mirror of mirrors) out.push({ ...a, address: mirror + a.address.slice(key.length), canonical: a.address, form: { key, mirror } });
    }
  }
  return out;
}

(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-osc-parity-'));
  const dataDir = path.join(root, 'data');
  const showDir = path.join(root, 'show');
  for (const d of [dataDir, showDir]) fs.mkdirSync(d);
  const logFile = path.join(root, 'server.log');
  const wav = path.join(showDir, 'silence.wav').replace(/\\/g, '/');
  H.writeWav(wav, 30);
  const savedShow = path.join(showDir, 'saved.liveplay').replace(/\\/g, '/');
  const saveAsShow = path.join(showDir, 'saved-as.liveplay').replace(/\\/g, '/');
  const crashBefore = H.crashLogs([dataDir, path.dirname(H.EXE)]);
  let pid = 0;

  const cue = (uuid, name) => ({
    uuid, type: 'audio', displayName: name, mediaServerPath: wav,
    endBehavior: { action: 'nothing' }, duckingBehavior: { mode: 'no-ducking' },
  });
  const DOC = {
    name: 'osc-parity', version: '2.6.0', busSchema: 2, folderPath: showDir.replace(/\\/g, '/'),
    settings: { indexDisplayStart: 1 },
    items: [cue('cue-1', 'One'), cue('cue-2', 'Two'), cue('cue-3', 'Three')],
  };

  const post = (p, body = {}) => rest(p, { method: 'POST', body });
  let ws = null;
  // A WebSocket command as the desktop sends it: 400 when an error frame answers.
  const wsCommand = async (msg) => {
    const from = ws.frames.length;
    ws.send(msg);
    await sleep(150);
    const err = ws.frames.slice(from).map(f => { try { return JSON.parse(f); } catch { return {}; } })
      .find(f => f.type === 'error');
    return err ? { status: 400, body: err } : { status: 200, body: null };
  };
  const play = (uuid) => post(`/api/project/items/${uuid}/play`);
  let bus = { id: '', number: null };
  let limiterAtStart = true;

  // The starting state of every run: a fresh show (for what changes the
  // document) or the same show with the transport, mixer and master reset.
  async function reset(doc) {
    await post('/api/transport/stop_all', { fade_ms: 0 });
    await rest('/api/preview', { method: 'DELETE' });
    if (doc) {
      const r = await rest('/api/project/document', { method: 'PUT', body: DOC });
      if (r.status !== 200) throw new Error(`PUT /api/project/document: HTTP ${r.status} ${short(r.body)}`);
      await sleep(400);
      // A show's buses outlive a new document: made once, found after.
      const list = (await rest('/api/buses')).body;
      let b = (Array.isArray(list) ? list : list?.buses || []).find(x => x.name === 'Parity');
      if (!b) {
        const made = await post('/api/buses', { name: 'Parity' });
        b = (await rest(`/api/buses/${encodeURIComponent(made.body?.id || '')}`)).body;
      }
      bus.id = b?.id || '';
      bus.number = b?.number ?? null;
      await post('/api/project/cart', { slot: 0, itemUuid: 'cue-2' });
    }
    await post('/api/buses/pfl/clear');
    await post('/api/selection', { itemUuid: '' });
    ws.send({ type: 'set_next_item', item_uuid: '' });
    await post('/api/master/gain', { db: 0 });
    await post('/api/master/limiter', { enabled: limiterAtStart });
    await post('/api/master/ceiling', { db: -0.3 });
    await post('/api/ui/showmode', { enabled: false });
    await post('/api/preview/mono', { mono: false });
    if (bus.id) ws.send({ type: 'bus_mute', busId: bus.id, mute: false });
    for (const u of ['cue-1', 'cue-2', 'cue-3']) ws.send({ type: 'gain', item_uuid: u, db: 0 });
    for (const f of [savedShow + '.parity-save', saveAsShow]) { try { fs.rmSync(f); } catch { /* none */ } }
    await sleep(100);   // the socket's commands, in order, before anything else
  }

  // What a command can change, as REST reads it.
  async function snap() {
    const s = await H.summary();
    const pv = (await rest('/api/preview')).body || {};
    const cues = (await rest('/api/cues')).body;
    return {
      open: s.hasOpenProject,
      items: (await rest('/api/project/items?offset=0&limit=1')).body?.total ?? null,
      // How far in, to the nearest 3 s: a seek shows, a few ms between runs doesn't.
      playing: (s.playing || []).map(p => `${p.itemUuid}:${p.transport}:${Math.floor((p.elapsedSec || 0) / 3)}`).sort(),
      selection: s.selection?.itemUuid ?? null,
      next: s.next?.itemUuid ?? null,
      cart: (s.cart || []).map(c => `${c.slot}:${c.itemUuid}`).sort(),
      buses: (s.buses || []).map(b => `${b.name}:${b.mute}:${b.pfl}:${b.monoCheck ?? ''}`).sort(),
      master: Math.round(((await rest('/api/master/gain')).body?.db ?? NaN) * 100) / 100,
      limiter: (await rest('/api/master/limiter')).body?.enabled,
      showmode: (await rest('/api/ui/showmode')).body?.enabled,
      preview: `${pv.active}:${pv.itemUuid}`,
      gains: (Array.isArray(cues) ? cues : []).map(c => c.gain_db).sort(),
      saved: [fs.existsSync(savedShow + '.parity-save'), fs.existsSync(saveAsShow)],
    };
  }

  // ---- The recipes: the OSC message for each command, and its REST twin ---------
  // `osc` is the address after the target's prefix, or the whole address;
  // `twin` is what the covers name, sent the way a REST or WebSocket client
  // would; `setup` runs after the reset, before either; `wait` lets fades end.
  const CUE = 'cue-2';
  const R = {
    '/liveplay/showmode/toggle':  { twin: () => post('/api/ui/showmode') },
    '/liveplay/go':               { setup: () => wsCommand({ type: 'set_next_item', item_uuid: CUE }),
                                    twin: () => post('/api/transport/go') },
    '/liveplay/stop_all':         { args: [S('fade'), F(0.5)], setup: () => play('cue-1'), wait: 1200,
                                    twin: () => post('/api/transport/stop_all', { fade_ms: 500 }) },
    '/liveplay/stop_all/cut':     { setup: () => play('cue-1'), twin: () => post('/api/transport/stop_all', { fade_ms: 0 }) },
    '/liveplay/stop_current':     { args: [S('fade'), F(0)], setup: async () => { await play('cue-1'); await play('cue-3'); },
                                    twin: () => post('/api/transport/stop_current', { fade_ms: 0 }) },
    '/liveplay/stop_current/cut': { setup: async () => { await play('cue-1'); await play('cue-3'); },
                                    twin: () => post('/api/transport/stop_current', { fade_ms: 0 }) },
    '/liveplay/panic':            { setup: () => play('cue-1'), twin: () => post('/api/transport/panic') },
    '/liveplay/pause_toggle':     { setup: () => play('cue-1'), twin: () => post('/api/transport/pause_toggle') },
    '/liveplay/select/next':      { args: [S('scope'), S('show')], setup: () => post('/api/selection', { itemUuid: 'cue-1' }),
                                    twin: () => post('/api/selection', { delta: 1, scope: 'show' }) },
    '/liveplay/select/previous':  { setup: () => post('/api/selection', { itemUuid: 'cue-3' }),
                                    twin: () => post('/api/selection', { delta: -1 }) },
    '/liveplay/select/step':      { args: [I(2)], setup: () => post('/api/selection', { itemUuid: 'cue-1' }),
                                    twin: () => post('/api/selection', { delta: 2 }) },
    '/liveplay/selection/clear':  { setup: () => post('/api/selection', { itemUuid: CUE }),
                                    twin: () => post('/api/selection', { itemUuid: '' }) },
    '/liveplay/next/clear':       { setup: () => wsCommand({ type: 'set_next_item', item_uuid: 'cue-3' }),
                                    twin: () => wsCommand({ type: 'set_next_item', item_uuid: '' }) },

    // Cue verbs: cue 2 (the show counts from 1), by number and by uuid.
    '/liveplay/cue/<cue>/play':     { twin: () => play(CUE) },
    '/liveplay/cue/<cue>/stop':     { args: [S('fade'), F(0)], setup: () => play(CUE),
                                      twin: () => post(`/api/project/items/${CUE}/stop`, { fade_ms: 0 }) },
    '/liveplay/cue/<cue>/stop/cut': { setup: () => play(CUE), twin: () => post(`/api/project/items/${CUE}/stop`, { fade_ms: 0 }) },
    '/liveplay/cue/<cue>/arm':      { twin: () => wsCommand({ type: 'set_next_item', item_uuid: CUE }) },
    '/liveplay/cue/<cue>/select':   { twin: () => post('/api/selection', { itemUuid: CUE }) },
    '/liveplay/cue/<cue>/pause':    { setup: () => play(CUE), twin: () => post(`/api/project/items/${CUE}/pause`) },
    '/liveplay/cue/<cue>/resume':   { setup: async () => { await play(CUE); await post(`/api/project/items/${CUE}/pause`); },
                                      twin: () => post(`/api/project/items/${CUE}/resume`) },
    '/liveplay/cue/<cue>/preview':  { args: [S('from'), F(2)], twin: () => post('/api/preview', { itemUuid: CUE, startSeconds: 2 }) },
    '/liveplay/cue/<cue>/seek':     { args: [F(7)], setup: () => play(CUE), twin: () => post(`/api/project/items/${CUE}/seek`, { seconds: 7 }) },
    '/liveplay/cue/<cue>/gain':     { args: [F(-9)], twin: () => wsCommand({ type: 'gain', item_uuid: CUE, db: -9 }) },

    // Cart 1.1 (slot 0), which plays cue 2, in its three forms.
    '/liveplay/cart/<p.c>/play':     { twin: () => post('/api/transport/cart/0/0/play') },
    '/liveplay/cart/<p.c>/stop':     { setup: () => play(CUE), wait: 1500, twin: () => post('/api/transport/cart/0/0/stop') },
    '/liveplay/cart/<p.c>/stop/cut': { setup: () => play(CUE), twin: () => post(`/api/project/items/${CUE}/stop`, { fade_ms: 0 }) },
    '/liveplay/cart/<p.c>/pause':    { setup: () => play(CUE), twin: () => post(`/api/project/items/${CUE}/pause`) },
    '/liveplay/cart/<p.c>/resume':   { setup: async () => { await play(CUE); await post(`/api/project/items/${CUE}/pause`); },
                                       twin: () => post(`/api/project/items/${CUE}/resume`) },
    '/liveplay/cart/<p.c>/preview':  { args: [S('from'), F(2)], twin: () => post('/api/preview', { itemUuid: CUE, startSeconds: 2 }) },
    '/liveplay/cart/<p.c>/seek':     { args: [F(7)], setup: () => play(CUE), twin: () => post(`/api/project/items/${CUE}/seek`, { seconds: 7 }) },
    '/liveplay/cart/<p.c>/gain':     { args: [F(-9)], twin: () => wsCommand({ type: 'gain', item_uuid: CUE, db: -9 }) },
    '/liveplay/cart/<p.c>/bind':     { args: [S('3')], doc: true, twin: () => post('/api/project/cart', { slot: 0, itemUuid: 'cue-3' }) },
    '/liveplay/cart/<p.c>/clear':    { doc: true, twin: () => rest('/api/project/cart/0', { method: 'DELETE' }) },

    '/liveplay/master/gain/+':          { args: [F(2)], twin: () => post('/api/master/gain', { delta: 2 }) },
    '/liveplay/master/gain/-':          { args: [F(2)], twin: () => post('/api/master/gain', { delta: -2 }) },
    '/liveplay/master/limiter/toggle':  { twin: () => post('/api/master/limiter') },
    '/liveplay/master/ceiling':         { args: [F(-1.5)], twin: () => post('/api/master/ceiling', { db: -1.5 }) },
    '/liveplay/preview/stop':           { setup: () => post('/api/preview', { itemUuid: 'cue-1' }),
                                          twin: () => rest('/api/preview', { method: 'DELETE' }) },
    '/liveplay/preview/mono/toggle':    { twin: async () => {
      const pb = ((await H.summary()).buses || []).find(b => b.preview);
      return post('/api/preview/mono', { mono: !pb?.monoCheck });
    } },

    '/liveplay/project/load':    { args: [S(savedShow)], doc: true, wait: 800, twin: () => post('/api/project/load', { path: savedShow }) },
    '/liveplay/project/close':   { doc: true, twin: () => post('/api/project/close') },
    '/liveplay/project/save':    { doc: true, setup: async () => {
      await post('/api/project/save', { path: savedShow + '.parity-save' });
      fs.rmSync(savedShow + '.parity-save');
    }, twin: () => post('/api/project/save') },
    '/liveplay/project/save_as': { args: [S(saveAsShow)], doc: true, twin: () => post('/api/project/save', { path: saveAsShow }) },

    // The Parity bus, by its number and by its id.
    '/liveplay/bus/<bus>/mute/toggle': { twin: () => wsCommand({ type: 'bus_mute', busId: bus.id }) },
    '/liveplay/bus/<bus>/pfl/toggle':  { twin: () => wsCommand({ type: 'bus_pfl', busId: bus.id }) },
    '/liveplay/pfl/clear':             { setup: () => wsCommand({ type: 'bus_pfl', busId: bus.id, pfl: true }),
                                         twin: () => post('/api/buses/pfl/clear') },
  };

  // The prefix a form spells for this suite's target.
  const spell = (prefix) => ({
    '/liveplay/cue/<cue>': '/liveplay/cue/2', '/liveplay/cue_id/<uuid>': `/liveplay/cue_id/${CUE}`,
    '/liveplay/cart/<p.c>': '/liveplay/cart/1.1', '/liveplay/cart/page/<p>/<c>': '/liveplay/cart/page/1/1',
    '/liveplay/cart/slot/<slot>': '/liveplay/cart/slot/0',
    '/liveplay/bus/<bus>': `/liveplay/bus/${bus.number}`, '/liveplay/bus_id/<id>': `/liveplay/bus_id/${bus.id}`,
  })[prefix];
  // The concrete address for an expanded entry.
  const concrete = (a) => {
    for (const p of ['/liveplay/cue/<cue>', '/liveplay/cue_id/<uuid>', '/liveplay/cart/<p.c>', '/liveplay/cart/page/<p>/<c>',
                     '/liveplay/cart/slot/<slot>', '/liveplay/bus/<bus>', '/liveplay/bus_id/<id>'])
      if (a.address.startsWith(p + '/')) return spell(p) + a.address.slice(p.length);
    return a.address;
  };

  try {
    pid = await H.startServer(dataDir, logFile);
    ok('the server answers', await H.eventually(async () => {
      try { return (await fetch(H.BASE + '/api/health', { signal: AbortSignal.timeout(5000) })).ok; } catch { return false; }
    }, 10000));
    let r = await H.patchOsc({ enabled: true, port: H.OSC1 });
    ok('OSC is on', r.status === 200, short(r.body));
    ws = H.socket();
    await ws.opened;
    limiterAtStart = (await rest('/api/master/limiter')).body?.enabled ?? true;
    await reset(true);
    r = await post('/api/project/save', { path: savedShow });
    ok('a show, saved for the load recipe', r.status === 200 && fs.existsSync(savedShow), `HTTP ${r.status} ${short(r.body)}`);
    ok(`a bus to aim at: number ${bus.number}, id ${bus.id}`, !!bus.id && bus.number !== null);

    const a = await H.udp();
    let m = await a.ask('/liveplay/alwaysReply', [I(1)]);
    ok('alwaysReply is on, so every command answers', reply(m || { args: [] }).status === 'ok');

    // ---- 1. Every command address ---------------------------------------------------------
    const commands = expanded().filter(x => x.kind === 'trigger' || x.kind === 'value');
    const missing = commands.filter(x => !R[x.canonical || x.address]).map(x => x.address);
    ok(`every command address in osc.json has a recipe here (${commands.length} with their forms)`, missing.length === 0,
       missing.join(', '));
    for (const x of commands) {
      const recipe = R[x.canonical || x.address];
      if (!recipe) continue;
      const address = concrete(x);
      const runs = {};
      for (const side of ['osc', 'rest']) {
        await reset(!!recipe.doc);
        if (recipe.setup) await recipe.setup();
        await sleep(150);
        let good, detail;
        if (side === 'osc') {
          m = await a.ask(address, recipe.args || [], 30000);
          const j = m ? reply(m) : {};
          good = j.status === 'ok';
          detail = j.status === 'ok' ? 'ok' : `${j.status}: ${j.data?.message}`;
        } else {
          const t = await recipe.twin();
          good = t.status >= 200 && t.status < 300;
          detail = `HTTP ${t.status}${good ? '' : ' ' + short(t.body, 100)}`;
        }
        await sleep(recipe.wait || 400);
        runs[side] = { good, detail, state: await snap() };
      }
      const same = JSON.stringify(runs.osc.state) === JSON.stringify(runs.rest.state);
      const diff = Object.keys(runs.osc.state).filter(k => JSON.stringify(runs.osc.state[k]) !== JSON.stringify(runs.rest.state[k]))
        .map(k => `${k}: osc ${short(runs.osc.state[k], 80)} / rest ${short(runs.rest.state[k], 80)}`).join('; ');
      ok(`${address} does what its covers do`, runs.osc.good === runs.rest.good && same && runs.osc.good,
         `osc ${runs.osc.detail}, rest ${runs.rest.detail}${diff ? '; ' + diff : ''}`);
    }
    await reset(true);

    // ---- 2. Every tunnel route ----------------------------------------------------------------------
    const t = await H.tcp();
    const tunnel = async (method, p, body) => {
      const args = [S(method), S(p)];
      if (body !== undefined) args.push(S(JSON.stringify(body)));
      const x = await t.ask('/liveplay/api', args, 30000);
      const j = x ? reply(x) : {};
      return { status: j.data?.http ?? 0, body: j.data?.body, refusal: j.data?.http === undefined ? (j.data?.message || j.status) : null };
    };
    const topOrder = ((await rest('/api/project/items?offset=0&limit=1000')).body?.items || []).map(i => i.uuid);
    const tabs = (await rest('/api/project/tabs')).body || {};
    const keys = (await rest('/api/project/cart-keys')).body || {};
    const meta = `?path=${encodeURIComponent(wav)}`;
    const made = { buses: [], mixers: [] };
    // Each probe: the request, sent both ways; `data` compares the bodies too.
    const P = {
      'GET /api/auth/status': { data: true },
      'GET /api/auth/me': { data: true },
      'GET /api/project': { data: true },
      'PUT /api/project/document': { body: DOC },
      'POST /api/project/repair': { body: {} },
      'POST /api/project/items': { body: {}, data: true },
      'DELETE /api/project/items/<string>': { path: '/api/project/items/no-such', data: true },
      'POST /api/project/items/reorder': { body: { uuids: topOrder } },
      'PUT /api/project/tabs': { body: { playlistTabs: tabs.playlistTabs || [], cartPages: tabs.cartPages || [] }, data: true },
      'GET /api/project/cart-keys': { data: true },
      'PUT /api/project/cart-keys': { body: keys, data: true },
      'GET /api/devices': { data: true },
      'POST /api/devices/open': { body: { name: 'liveplay-osc-parity: no such device' }, data: true },
      'POST /api/devices/close': { body: {}, data: true },
      'GET /api/cues': { data: true },
      'POST /api/cues': { body: {}, data: true },
      'GET /api/cues/<string>': { path: '/api/cues/no-such', data: true },
      'DELETE /api/cues/<string>': { path: '/api/cues/no-such', data: true },
      'POST /api/cues/<string>/play': { path: '/api/cues/no-such/play', body: {}, data: true },
      'POST /api/cues/<string>/stop': { path: '/api/cues/no-such/stop', body: {}, data: true },
      'POST /api/cues/<string>/gain': { path: '/api/cues/no-such/gain', body: { db: -3 }, data: true },
      'POST /api/cues/<string>/fade': { path: '/api/cues/no-such/fade', body: { in_ms: 0, out_ms: 0 }, data: true },
      'POST /api/cues/<string>/ltc': { path: '/api/cues/no-such/ltc', body: {}, data: true },
      'POST /api/buses': { body: { name: 'Tunnel' }, keep: (b) => made.buses.push(b?.id) },
      'DELETE /api/buses/<string>': { path: () => `/api/buses/${encodeURIComponent(made.buses.shift() || 'none')}` },
      'GET /api/mixers': { data: true },
      'POST /api/mixers': { body: { name: 'Tunnel' }, keep: (b) => made.mixers.push(b?.id) },
      'POST /api/mixers/<string>/mute': { path: () => `/api/mixers/${encodeURIComponent(made.mixers[0] || 'none')}/mute`,
                                          body: { muted: true }, data: true, before: 'DELETE /api/mixers/<string>' },
      'DELETE /api/mixers/<string>': { path: () => `/api/mixers/${encodeURIComponent(made.mixers.shift() || 'none')}` },
      'POST /api/routing/item_to_mixer': { body: {}, data: true },
      'POST /api/routing/mixer_to_master': { body: {}, data: true },
      'POST /api/routing/master_to_device': { body: {}, data: true },
      'GET /api/metadata': { path: '/api/metadata' + meta, data: true },
      'GET /api/waveform/<string>': { path: '/api/waveform/no-such', data: true },
      'GET /api/waveform_path': { path: `/api/waveform_path${meta}&buckets=50`, data: true },
      'POST /api/waveform_generate': { body: {}, data: true },
      'GET /api/media/missing': { data: true },
      'GET /api/events/plugins': { data: true },
      'GET /api/events/connections': { data: true },
      'POST /api/events/test': { body: {}, data: true },
      'GET /api/events/jobs/<string>': { path: '/api/events/jobs/no-such', data: true },
      'POST /api/events/options': { body: {}, data: true },
      'POST /api/events/discover': { body: {}, data: true },
      // Internal: the live paths the plugin will use (WP9), reachable as any route.
      'POST /api/buses/<string>/pan': { path: '/api/buses/no-such/pan', body: { pan: 0 }, data: true },
      'POST /api/buses/<string>/send': { path: '/api/buses/no-such/send', body: {}, data: true },
      'POST /api/buses/<string>/dsp': { path: '/api/buses/no-such/dsp', body: {}, data: true },
      'POST /api/mixers/<string>/gain': { path: '/api/mixers/no-such/gain', body: { db: 0 }, data: true },
    };
    const tunnelled = Object.entries(MAP.catalog)
      .filter(([k, v]) => (v.status === 'tunnel' || v.status === 'internal') && /^(GET|POST|PUT|PATCH|DELETE) /.test(k))
      .map(([k]) => k);
    const unprobed = tunnelled.filter(k => !P[k]);
    ok(`every tunnel and internal route in osc.json has a probe here (${tunnelled.length})`, unprobed.length === 0, unprobed.join(', '));
    const vias = Object.entries(MAP.catalog).filter(([, v]) => v.status === 'tunnel' && v.via).map(([k, v]) => `${k} via ${v.via}`);
    ok('...and every WebSocket entry left to it names a route that is probed', vias.every(s => P[s.split(' via ')[1]]), vias.join(', '));
    // A route that uses what an earlier one made goes just before the one that removes it.
    const order = tunnelled.filter(k => !P[k]?.before);
    for (const k of tunnelled.filter(k => P[k]?.before)) {
      const at = order.indexOf(P[k].before);
      order.splice(at < 0 ? order.length : at, 0, k);
    }
    for (const key of order) {
      const probe = P[key];
      if (!probe) continue;
      const [method, route] = key.split(' ');
      const p = typeof probe.path === 'function' ? probe.path() : probe.path || route;
      const viaTunnel = await tunnel(method, p, probe.body);
      if (probe.keep) probe.keep(viaTunnel.body);
      const p2 = typeof probe.path === 'function' ? probe.path() : p;
      const direct = await rest(p2, { method, body: probe.body });
      if (probe.keep) probe.keep(direct.body);
      const sameBody = !probe.data || JSON.stringify(viaTunnel.body) === JSON.stringify(direct.body);
      ok(`${key} through the tunnel answers as REST does`, !viaTunnel.refusal && viaTunnel.status === direct.status && sameBody,
         viaTunnel.refusal ? `refused: ${viaTunnel.refusal}` :
           `tunnel ${viaTunnel.status} ${sameBody ? '' : short(viaTunnel.body, 100)}, REST ${direct.status} ${sameBody ? '' : short(direct.body, 100)}`);
    }

    // ---- 3. Every excluded route, refused ---------------------------------------------------------
    const excluded = Object.entries(MAP.catalog)
      .filter(([k, v]) => v.status === 'excluded' && /^(GET|POST|PUT|PATCH|DELETE) \/api\//.test(k)).map(([k]) => k);
    const through = [];
    for (const key of excluded) {
      const [method, route] = key.split(' ');
      const p = route.replace(/<string>/g, 'x').replace(/<int>/g, '1').replace(/<path>/g, 'a/b');
      const x = await tunnel(method, p, method === 'GET' || method === 'DELETE' ? undefined : {});
      await sleep(70);   // refusals are errors: within the 20-a-second budget, every one is answered
      if (!x.refusal || !/isn't reachable over OSC|own routes/.test(x.refusal)) through.push(`${key}: ${x.refusal || x.status}`);
    }
    ok(`the tunnel refuses every route osc.json excludes (${excluded.length}), before any request`, through.length === 0,
       through.join('; '));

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

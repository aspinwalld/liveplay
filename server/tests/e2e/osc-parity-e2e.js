// OSC parity (OSC WP6, WP7), walking docs-site/public/api/osc.json in a real server:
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
//     request;
//   * (WP7) every leaf, in every form and at every kind of target (a cue by
//     number, uuid and the selected/next/current words, a bound and an empty
//     cart, a bus by number, role and id, a send, an EQ band, each output,
//     each show setting), reads what REST reports at that moment, worked out
//     here from REST alone; every discrete leaf is written and answers its
//     value, which REST then holds; a continuous leaf says WP9 writes it and
//     a read-only one refuses a value; patterns read and write as §3.7 says;
//     and the queries answer what their routes do.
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

  // `duration` as the desktop stores it once it has read the file: a stopped
  // cue's length comes from it.
  const cue = (uuid, name) => ({
    uuid, type: 'audio', displayName: name, mediaServerPath: wav, duration: 30,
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
      open: s.project?.hasOpenProject,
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

    // ---- 2. Every leaf: read as REST reports it, the discrete ones written; the queries ----------
    // A state with something in every leaf: cue 1 playing, cue 3 paused and
    // selected, cue 2 armed (trimmed, quieter, coloured) and on cart 1.1 while
    // cart 1.2 is empty, cue 2 in Preview, the Parity bus sending to an Aux
    // bus before its fader, with one EQ band.
    const lt = await H.tcp();
    const busList = async () => { const b = (await rest('/api/buses')).body; return Array.isArray(b) ? b : b?.buses || []; };
    let aux = (await busList()).find(b => b.name === 'Parity Aux');
    if (!aux) {
      const made = await post('/api/buses', { name: 'Parity Aux' });
      aux = (await rest(`/api/buses/${encodeURIComponent(made.body?.id || '')}`)).body;
    }
    r = await rest(`/api/buses/${bus.id}`, { method: 'PATCH', body: {
      sends: [{ id: aux.id, levelDb: -6, tap: 'pre' }],
      dsp: { eq: [{ on: true, type: 'bell', freq: 1000, gain: 3, q: 1 }] } } });
    ok(`the Parity bus sends to an Aux bus (number ${aux.number}) and has an EQ band`, r.status === 200 && aux.number != null,
       short(r.body));
    await rest('/api/project/items/cue-2', { method: 'PATCH', body: { volume: 0.5, color: '#336699', inPoint: 2, outPoint: 12 } });
    await play('cue-1');
    await play('cue-3');
    await post('/api/project/items/cue-3/pause');
    await post('/api/selection', { itemUuid: 'cue-3' });
    await wsCommand({ type: 'set_next_item', item_uuid: 'cue-2' });
    await post('/api/preview', { itemUuid: 'cue-2' });
    await sleep(400);
    const s0 = await H.summary();
    ok('...cue 1 plays, cue 3 is paused, cue 2 is armed and in Preview',
       s0.playing?.some(p => p.itemUuid === 'cue-1' && p.transport === 'playing') &&
       s0.playing?.some(p => p.itemUuid === 'cue-3' && p.transport === 'paused') && s0.next?.itemUuid === 'cue-2' &&
       s0.preview?.active === true, short({ playing: s0.playing, next: s0.next, preview: s0.preview }));

    // REST, read the way the leaf is: each route once per leaf.
    const dB = (lin) => (lin <= 0.0001 ? -120 : 20 * Math.log10(lin));
    const fader = (db) => Math.min(1, Math.max(0, (db + 60) / 72));
    const trimmed = (it) => { const d = it.duration || 0, i = it.inPoint || 0, o = it.outPoint || 0; return Math.max(0, (o > i ? o : d) - i); };
    const fromClock = (txt) => {
      const neg = txt.startsWith('-'), parts = txt.replace('-', '').split(':').map(Number);
      return parts.reduce((a, x) => a * 60 + x, 0) * (neg ? -1 : 1);
    };
    const canon = (v) => Array.isArray(v) ? v.map(canon)
      : v && typeof v === 'object' ? Object.fromEntries(Object.keys(v).sort().map(k => [k, canon(v[k])])) : v;
    const restNow = () => {
      const memo = {};
      const get = (p) => (memo[p] ??= rest(p).then(x => x.body));
      const items = async () => {
        if (memo.items) return memo.items;
        const start = (await get('/api/project/header'))?.settings?.indexDisplayStart ?? 0;
        const byUuid = new Map();
        const walk = (list, at) => list.forEach((it, k) => {
          const index = [...at, k];
          byUuid.set(it.uuid, { ...it, number: index.map(n => n + start).join('.') });
          if (it.type === 'group') walk(it.children || [], index);
        });
        walk((await get('/api/project/items?offset=0&limit=1000'))?.items || [], []);
        for (const it of (await get('/api/project/header'))?.cartOnlyItems || []) if (!byUuid.has(it.uuid)) byUuid.set(it.uuid, { ...it, number: '' });
        return (memo.items = { byUuid, start });
      };
      return { get, items, summary: () => get('/api/state/summary') };
    };
    const currentOf = (s) => {
      const on = (s.playing || []).filter(p => p.itemUuid).sort((a, b) => (b.triggerSeq || 0) - (a.triggerSeq || 0));
      return (on.find(p => p.transport === 'playing' || p.transport === 'fading_in') || on.find(p => p.transport === 'paused'))?.itemUuid || '';
    };
    const busOf = (list, spelled) => list.find(b => spelled === 'master' ? b.master : spelled === 'preview' ? b.preview :
                                                    b.id === spelled || String(b.number) === String(spelled));
    const V = (type, value, tol) => ({ type, value, tol });
    const valueOf = (type, v) => {
      if (v === null || v === undefined) return V('N');
      if (type === 'bool' || typeof v === 'boolean') return V('i', v ? 1 : 0);
      if (type === 'int') return V('i', Math.trunc(v));
      if (type === 'float') return V('f', v, 0.001);
      if (typeof v === 'object') return V('json', v);
      return V('s', String(v));
    };
    const ABSENT = { type: 'absent' };
    // The cue a cue or cart target names, by REST.
    const cueOf = async (t, R0) => {
      const s = await R0.summary(), { byUuid } = await R0.items();
      let uuid = '', cart = null;
      if (t.slot !== undefined) {
        cart = (s.cart || []).find(c => c.slot === t.slot) || null;
        uuid = cart && cart.type !== 'tab' ? cart.itemUuid : '';
      } else if (t.uuid) uuid = t.uuid;
      else if (t.cue === 'selected') uuid = s.selection?.itemUuid || '';
      else if (t.cue === 'next') uuid = s.next?.itemUuid || '';
      else if (t.cue === 'current') uuid = currentOf(s);
      else uuid = [...byUuid.values()].find(i => i.number === t.cue)?.uuid || '';
      return { s, uuid, cart, it: uuid ? byUuid.get(uuid) : null };
    };

    // What REST says a leaf is: `t` the target, `leaf` the address past it.
    const want = async (x, t, leaf, R0) => {
      const h = x.handler;
      if (h.startsWith('cue.')) {
        const { s, uuid, cart, it } = await cueOf(t, R0);
        const isCart = t.slot !== undefined;
        const p = uuid ? (s.playing || []).find(q => q.itemUuid === uuid) : null;
        const transport = cart?.type === 'tab' ? (cart.playing ? 'playing' : 'stopped') : (p?.transport || 'stopped');
        const times = it && (p ? { e: p.elapsedSec, r: p.remainingSec, d: p.durationSec } : { e: 0, r: trimmed(it), d: trimmed(it) });
        const live = p?.transport === 'playing';   // its times move between the two reads
        switch (leaf) {
          case 'name': return V('s', isCart ? (cart?.name ?? '') : (it?.displayName ?? ''));
          case 'color': return V('s', isCart ? (cart?.color ?? '') : (it?.color ?? ''));
          case 'volume': return it ? V('f', dB(it.volume ?? 1), 0.01) : ABSENT;
          case 'transport': return V('s', transport);
          case 'playing': return V('i', ['playing', 'fading_in', 'fading_out'].includes(transport) ? 1 : 0);
          case 'paused': return V('i', transport === 'paused' ? 1 : 0);
          case 'armed': return V('i', uuid && s.next?.source === 'override' && s.next?.itemUuid === uuid ? 1 : 0);
          case 'selected': return V('i', uuid && (await R0.get('/api/selection'))?.itemUuid === uuid ? 1 : 0);
          case 'number': return V('s', it?.number ?? '');
          case 'id': return V('s', isCart ? (cart?.itemUuid ?? '') : uuid);
          case 'type': return V('s', isCart ? (cart?.type ?? '') : (it?.type ?? ''));
          case 'duration': return times ? V('f', times.d, 0.01) : ABSENT;
          case 'elapsed': return times ? V('f', times.e, live ? 0.5 : 0.01) : ABSENT;
          case 'remaining': return times ? V('f', times.r, live ? 0.5 : 0.01) : ABSENT;
          case 'progress': return times ? V('f', times.d > 0 ? Math.min(1, times.e / times.d) : 0, live ? 0.05 : 0.001) : ABSENT;
          case 'elapsed/text': return times ? V('clock', times.e, live ? 0.5 : 0.1) : ABSENT;
          case 'remaining/text': return times ? V('clock', -times.r, live ? 0.5 : 0.1) : ABSENT;
        }
        return { type: 'unknown cue leaf ' + leaf };
      }
      if (h.startsWith('bus.')) {
        const list = await R0.get('/api/buses');
        let at = busOf(list, t.bus);
        // A field the bus doesn't have, a send it doesn't make or a band past
        // its last: an error, not a value.
        for (const part of x.field.split('.')) {
          const name = part.replace('[]', '');
          if (!at || typeof at !== 'object' || !(name in at)) return ABSENT;
          at = at[name];
          if (part === 'sends[]') at = (at || []).find(sd => sd.id === busOf(list, t.dest)?.id);
          else if (part === 'eq[]') at = (at || [])[t.band - 1];
          if (at === undefined) return ABSENT;
        }
        if (h === 'bus.fader' || h === 'bus.send_fader') return V('f', fader(at), 0.001);
        return valueOf(x.type, at);
      }
      switch (h) {
        case 'system.version': return V('s', (await R0.summary()).server?.version);
        case 'ui.showmode': return V('i', (await R0.get('/api/ui/showmode')).enabled ? 1 : 0);
        case 'ui.locale': return V('s', (await R0.get('/api/ui/locale')).locale);
        case 'master.gain': return V('f', (await R0.get('/api/master/gain')).db, 0.001);
        case 'master.fader': return V('f', fader((await R0.get('/api/master/gain')).db), 0.001);
        case 'master.limiter': return V('i', (await R0.get('/api/master/limiter')).enabled ? 1 : 0);
        case 'master.trim': return V('f', (await R0.get(`/api/master/channels/${t.out - 1}/gain`)).db, 0.001);
        case 'preview.mono': return V('i', (await R0.get('/api/buses')).find(b => b.preview)?.monoCheck ? 1 : 0);
        case 'advance.read': return leaf === 'pending' ? V('i', 0) : leaf === 'from' ? V('s', '') : V('f', 0);
        case 'project.progress': {
          const pr = await R0.get('/api/project/progress');
          return V('f', pr.total > 0 ? pr.loaded / pr.total : (pr.loading ? 0 : 1), 0.001);
        }
        case 'project.setting': return valueOf(MAP.settings[t.key].type, (await R0.get('/api/project/header')).settings?.[t.key] ?? null);
      }
      const { byUuid, start } = await R0.items();
      const numberOf = (u) => (u && byUuid.get(u)?.number) || '';
      if (h === 'project.read') {
        const s = await R0.summary();
        if (leaf === 'version') return V('s', (await R0.get('/api/project/header')).version ?? '');
        if (leaf === 'name') return V('s', s.project?.name ?? '');
        return V('i', (leaf === 'open' ? s.project?.hasOpenProject : s.project?.audioLoading) ? 1 : 0);
      }
      if (h === 'preview.read') {
        const pv = await R0.get('/api/preview');
        return leaf === 'active' ? V('i', pv.active ? 1 : 0) : leaf === 'id' ? V('s', pv.itemUuid) : V('s', numberOf(pv.itemUuid));
      }
      if (h === 'selection.read') {
        const u = (await R0.get('/api/selection')).itemUuid || '';
        return leaf === 'id' ? V('s', u) : leaf === 'number' ? V('s', numberOf(u)) : V('s', (u && byUuid.get(u)?.displayName) || '');
      }
      if (h === 'next.read') {
        const n = (await R0.summary()).next || {};
        if (leaf === 'number') return V('s', n.index ? n.index.map(k => k + start).join('.') : '');
        return V('s', (leaf === 'id' ? n.itemUuid : n[leaf]) ?? '');
      }
      return { type: 'unknown handler ' + h };
    };
    // '' when what OSC answered is what REST says; otherwise how it differs.
    const same = (m, w) => {
      if (!m) return 'no answer';
      if (w.type === 'absent') return m.address.startsWith('/liveplay/reply/') && reply(m).status === 'error' ? '' : `answered ${short(m.args)}`;
      if (m.address.startsWith('/liveplay/reply/')) return `error: ${reply(m).data?.message}`;
      const a = m.args[0] || {};
      const v = typeof a.value === 'bigint' ? Number(a.value) : a.value;
      switch (w.type) {
        case 'f': return a.type === 'f' && Math.abs(v - w.value) <= Math.max(w.tol ?? 0.001, Math.abs(w.value) * 1e-5) ? '' : `${a.type}:${v} not ${w.value}`;
        case 'i': return a.type === 'i' && v === w.value ? '' : `${a.type}:${v} not i:${w.value}`;
        case 's': return a.type === 's' && v === w.value ? '' : `${a.type}:${JSON.stringify(v)} not ${JSON.stringify(w.value)}`;
        case 'N': return a.type === 'N' ? '' : `${a.type}:${v} not N`;
        case 'json': { let p; try { p = JSON.parse(v); } catch { /* not JSON */ }
                       return a.type === 's' && JSON.stringify(canon(p)) === JSON.stringify(canon(w.value)) ? '' : `${a.type}:${v} not ${JSON.stringify(w.value)}`; }
        case 'clock': return a.type === 's' && /^-?(\d+:)?\d\d:\d\d(\.\d)?$/.test(v) && Math.abs(fromClock(v) - w.value) <= w.tol
          ? '' : `${a.type}:${v} not about ${w.value}`;
      }
      return w.type;
    };

    // The targets each form is read at, and what they are.
    const PREFIX = {
      '/liveplay/cue/<cue>': () => ['1', '2', '3', 'selected', 'next', 'current'].map(c => ({ at: `/liveplay/cue/${c}`, cue: c })),
      '/liveplay/cue_id/<uuid>': () => ['cue-1', 'cue-2', 'cue-3'].map(u => ({ at: `/liveplay/cue_id/${u}`, uuid: u })),
      '/liveplay/cart/<p.c>': () => [{ at: '/liveplay/cart/1.1', slot: 0 }, { at: '/liveplay/cart/1.2', slot: 1 }],
      '/liveplay/cart/page/<p>/<c>': () => [{ at: '/liveplay/cart/page/1/1', slot: 0 }, { at: '/liveplay/cart/page/1/2', slot: 1 }],
      '/liveplay/cart/slot/<slot>': () => [{ at: '/liveplay/cart/slot/0', slot: 0 }, { at: '/liveplay/cart/slot/1', slot: 1 }],
      '/liveplay/bus/<bus>': () => [bus.number, aux.number, 'master', 'preview'].filter(b => b != null)
        .map(b => ({ at: `/liveplay/bus/${b}`, bus: String(b) })),
      '/liveplay/bus_id/<id>': () => [bus.id, aux.id].map(id => ({ at: `/liveplay/bus_id/${id}`, bus: id })),
      '/liveplay/master/channel/<out>': () => [1, 2].map(o => ({ at: `/liveplay/master/channel/${o}`, out: o })),
      '/liveplay/project/setting/<key>': () => Object.keys(MAP.settings).map(k => ({ at: `/liveplay/project/setting/${k}`, key: k })),
    };
    const forms = (x) => {
      const p = Object.keys(PREFIX).find(k => x.address === k || x.address.startsWith(k + '/'));
      if (!p) return [{ address: x.address, t: {}, leaf: x.address.split('/').pop() }];
      const leaf = x.address.slice(p.length + 1);
      return PREFIX[p]().map(t => ({
        address: t.at + (leaf ? '/' + leaf.replace('<dest>', String(aux.number)).replace('<band>', '1') : ''),
        t: { ...t, dest: String(aux.number), band: 1 }, leaf,
      }));
    };

    const leaves = expanded().filter(x => x.kind === 'leaf' && x.class !== 'meter');
    let reads = 0;
    for (const x of leaves) {
      const fails = [];
      for (const f of forms(x)) {
        const got = await lt.ask(f.address);
        const w = await want(x, f.t, f.leaf, restNow());
        const why = same(got, w) || (got && w.type !== 'absent' && got.address !== f.address ? `answered on ${got.address}` : '');
        if (why) fails.push(`${f.address}: ${why}`);
        reads++;
      }
      ok(`${x.address} reads what REST reports`, fails.length === 0, fails.slice(0, 4).join('; '));
    }
    ok(`every leaf but the meters was read, in every form (${leaves.length} leaves, ${reads} reads)`, reads > 400);

    // ---- The discrete leaves, written ----
    const restItem = async (u) => (await restNow().items()).byUuid.get(u);
    const restBus = async (id) => (await busList()).find(b => b.id === id);
    const header = async () => (await rest('/api/project/header')).body;
    const localeAtStart = (await rest('/api/ui/locale')).body?.locale;
    const masterBus = (await busList()).find(b => b.master);
    const masterId = masterBus.id, masterOut = masterBus.output?.target;
    const nextBand = ((await restBus(bus.id)).dsp?.eq?.length ?? 0) + 1;
    const parityId = bus.id, parityNumber = bus.number, freeNumber = 900 + (Date.now() % 90);
    const WRITES = [
      ['/liveplay/cue/2/name', S('Renamed'), V('s', 'Renamed'), async () => (await restItem('cue-2')).displayName === 'Renamed'],
      ['/liveplay/cue_id/cue-2/color', S('#112233'), V('s', '#112233'), async () => (await restItem('cue-2')).color === '#112233'],
      ['/liveplay/cue/2/volume', F(-6), V('f', -6, 0.01), async () => Math.abs(dB((await restItem('cue-2')).volume) + 6) < 0.01],
      ['/liveplay/cart/1.1/name', S('On the wall'), V('s', 'On the wall'), async () => (await restItem('cue-2')).displayName === 'On the wall'],
      ['/liveplay/cart/page/1/1/color', S('#445566'), V('s', '#445566'), async () => (await restItem('cue-2')).color === '#445566'],
      ['/liveplay/cart/slot/0/volume', F(-3), V('f', -3, 0.01), async () => Math.abs(dB((await restItem('cue-2')).volume) + 3) < 0.01],
      ['/liveplay/showmode', S('on'), V('i', 1), async () => (await rest('/api/ui/showmode')).body.enabled === true],
      ['/liveplay/locale', S('de'), V('s', 'de'), async () => (await rest('/api/ui/locale')).body.locale === 'de'],
      ['/liveplay/master/limiter', I(limiterAtStart ? 0 : 1), V('i', limiterAtStart ? 0 : 1),
        async () => (await rest('/api/master/limiter')).body.enabled === !limiterAtStart],
      ['/liveplay/master/channel/1/trim', F(-2.5), V('f', -2.5), async () => (await rest('/api/master/channels/0/gain')).body.db === -2.5],
      ['/liveplay/preview/mono', I(1), V('i', 1), async () => (await busList()).find(b => b.preview)?.monoCheck === true],
      [`/liveplay/bus_id/${parityId}/number`, I(freeNumber), V('i', freeNumber), async () => (await restBus(parityId)).number === freeNumber],
      // Renumbered, a bus answers on the address it was written at.
      [`/liveplay/bus/${freeNumber}/number`, F(parityNumber), V('i', parityNumber), async () => (await restBus(parityId)).number === parityNumber],
      [`/liveplay/bus/${parityNumber}/name`, S('Parity renamed'), V('s', 'Parity renamed'), async () => (await restBus(parityId)).name === 'Parity renamed'],
      [`/liveplay/bus/${parityNumber}/name`, S('Parity'), V('s', 'Parity'), async () => (await restBus(parityId)).name === 'Parity'],
      [`/liveplay/bus/${parityNumber}/color`, S('#778899'), V('s', '#778899'), async () => (await restBus(parityId)).color === '#778899'],
      [`/liveplay/bus/${parityNumber}/mute`, I(1), V('i', 1), async () => (await restBus(parityId)).mute === true],
      [`/liveplay/bus/${parityNumber}/pfl`, I(1), V('i', 1), async () => (await restBus(parityId)).pfl === true],
      [`/liveplay/bus/${parityNumber}/output/type`, S('none'), V('s', 'none'), async () => (await restBus(parityId)).output?.type === 'none'],
      // A new type goes to its own target: the output the master plays to, the master bus.
      [`/liveplay/bus/${parityNumber}/output/type`, S('output'), V('s', 'output'),
        async () => { const o = (await restBus(parityId)).output; return o?.type === 'output' && o?.target === masterOut; }],
      [`/liveplay/bus/${parityNumber}/output/type`, S('bus'), V('s', 'bus'),
        async () => { const o = (await restBus(parityId)).output; return o?.type === 'bus' && o?.target === masterId; }],
      [`/liveplay/bus/${parityNumber}/output/target`, S(aux.id), V('s', aux.id), async () => (await restBus(parityId)).output?.target === aux.id],
      [`/liveplay/bus/${parityNumber}/output/target`, S(masterId), V('s', masterId), async () => (await restBus(parityId)).output?.target === masterId],
      [`/liveplay/bus/${parityNumber}/send/${aux.number}/tap`, S('post'), V('s', 'post'), async () => (await restBus(parityId)).sends?.[0]?.tap === 'post'],
      [`/liveplay/bus/${parityNumber}/dsp/eq/enabled`, I(0), V('i', 0), async () => (await restBus(parityId)).dsp?.eqEnabled === false],
      [`/liveplay/bus/${parityNumber}/dsp/eq/1/type`, S('notch'), V('s', 'notch'), async () => (await restBus(parityId)).dsp?.eq?.[0]?.type === 'notch'],
      // The band after the last adds one.
      [`/liveplay/bus/${parityNumber}/dsp/eq/${nextBand}/on`, I(1), V('i', 1),
        async () => { const eq = (await restBus(parityId)).dsp?.eq || []; return eq.length === nextBand && eq[nextBand - 1]?.on === true; }],
      [`/liveplay/bus/${parityNumber}/dsp/dynamics/enabled`, I(1), V('i', 1), async () => (await restBus(parityId)).dsp?.dynEnabled === true],
      [`/liveplay/bus/${parityNumber}/dsp/gate/on`, I(1), V('i', 1), async () => (await restBus(parityId)).dsp?.gate?.on === true],
      [`/liveplay/bus/${parityNumber}/dsp/comp/on`, I(1), V('i', 1), async () => (await restBus(parityId)).dsp?.comp?.on === true],
    ];
    // Every show setting, written as its type; it answers what the show's
    // header then holds. The display start goes to 2 here and back to 1 below.
    for (const [key, spec] of Object.entries(MAP.settings)) {
      if (spec.writable === false) continue;
      const cur = (await header()).settings?.[key];
      let arg, stored;
      if (spec.type === 'bool') { arg = I(cur ? 0 : 1); stored = (v) => v === !cur; }
      else if (spec.type === 'enum') { const n = spec.values.find(v => v !== cur); arg = S(n); stored = (v) => v === n; }
      else if (spec.type === 'int') { const n = key === 'indexDisplayStart' ? 2 : spec.min + 1; arg = I(n); stored = (v) => v === n; }
      else if (spec.type === 'string') { arg = S(''); stored = (v) => v == null || v === ''; }
      else { arg = S(JSON.stringify({ attackMs: 5, releaseMs: 300, rmsWindowMs: 300 })); stored = (v) => !!v && typeof v === 'object'; }
      WRITES.push([`/liveplay/project/setting/${key}`, arg,
                   async () => valueOf(spec.type, (await header()).settings?.[key] ?? null),
                   async () => stored((await header()).settings?.[key])]);
    }
    // A write in any of a leaf's forms counts for it.
    const spells = (template, addr) => new RegExp('^' + template.replace(/[.]/g, '\\.').replace(/<[^>]+>/g, '[^/]+') + '$').test(addr);
    const missed = leaves.filter(x => x.form === null && x.writable && !x.continuous &&
      !leaves.some(y => (y.canonical || y.address) === x.address && WRITES.some(([addr]) => spells(y.address, addr))))
      .map(x => x.address);
    ok('every discrete leaf has a write here', missed.length === 0, missed.join(', '));
    for (const [address, arg, wanted, stored] of WRITES) {
      const got = await lt.ask(address, [arg]);
      const kept = await stored();
      const w = typeof wanted === 'function' ? await wanted() : wanted;
      const why = same(got, w) || (got && got.address !== address ? `answered on ${got.address}` : '');
      ok(`${address} ${short(arg.value)}: written, answered with its value, and REST has it`, !why && kept, `${why} rest ${kept}`);
    }
    // The show counts from 2 now: a cue's number reads it (the document is
    // read again after settings_patched), and the start goes back to 1.
    await lt.ask(`/liveplay/bus/${parityNumber}/output/type`, [S('none')]);
    const toNowhere = reply(await lt.ask(`/liveplay/bus/${parityNumber}/output/target`, [S(masterId)]) || { args: [] });
    ok('a bus that goes to no output takes a type before a target', toNowhere.status === 'error' &&
       /output\/type/.test(toNowhere.data?.message) && (await restBus(parityId)).output?.type === 'none', short(toNowhere));
    await lt.ask(`/liveplay/bus/${parityNumber}/output/type`, [S('bus')]);
    let m7 = await lt.ask('/liveplay/cue_id/cue-1/number');
    ok('a cue\'s number follows the display start written over OSC', m7?.args[0]?.value === '2', short(m7?.args));
    m7 = await lt.ask('/liveplay/project/setting/indexDisplayStart', [I(1)]);
    ok('...and back to 1', m7?.args[0]?.value === 1 && (await header()).settings?.indexDisplayStart === 1, short(m7?.args));
    // What isn't written here.
    const continuous = leaves.filter(x => x.continuous && x.form === null);
    const wp9 = [];
    for (const x of continuous) {
      const f = forms(x)[0];
      await sleep(60);   // refusals are held to 20 a second a client
      const got = await lt.ask(f.address, [F(0.5)]);
      if (reply(got || { args: [] }).status !== 'error' || !/WP9/.test(reply(got).data?.message)) wp9.push(`${f.address}: ${short(got?.args)}`);
    }
    ok(`a continuous leaf answers that WP9 writes it (${continuous.length})`, wp9.length === 0, wp9.join('; '));
    const readOnly = leaves.filter(x => !x.writable && x.form === null);
    const ro = [];
    for (const x of readOnly) {
      const f = forms(x)[0];
      await sleep(60);
      const got = await lt.ask(f.address, [S('x')]);
      if (reply(got || { args: [] }).status !== 'error' || !/read-only/.test(reply(got).data?.message)) ro.push(`${f.address}: ${short(got?.args)}`);
    }
    ok(`a read-only leaf refuses a value (${readOnly.length})`, ro.length === 0, ro.join('; '));
    let j = reply(await lt.ask('/liveplay/project/setting/outputTargetLevels', [S('{}')]));
    ok('...a setting LivePlay works out too', j.status === 'error' && /read-only/.test(j.data?.message), short(j));

    // ---- Patterns ----
    const all = async (c, address, args = [], ms = 600) => { c.drain(); c.send(address, args); return c.collect(ms); };
    let got = await all(lt, '/liveplay/cue/*/name');
    const R1 = restNow(), expectNames = [];
    for (const f of PREFIX['/liveplay/cue/<cue>']()) {
      const { uuid, it } = await cueOf(f, R1);
      if (uuid) expectNames.push(`${f.at}/name=${it?.displayName ?? ''}`);
    }
    const names = got.map(g => `${g.address}=${g.args[0]?.value}`);
    ok('a pattern reads every cue\'s name, the shortcut words too, each on its own address',
       JSON.stringify(names.sort()) === JSON.stringify(expectNames.sort()), `${names.join(', ')} / ${expectNames.join(', ')}`);
    const tabs0 = (await rest('/api/project/tabs')).body || {};
    const carts = (tabs0.cartPages?.length ? tabs0.cartPages : [{}]).reduce((n, p) => n + (p.size ?? tabs0.limits?.defaultCartsPerPage ?? 16), 0);
    got = await all(lt, '/liveplay/cart/*/name');
    ok(`...every cart on the wall, an empty one too (${carts})`, got.length === carts && got.every(g => /^\/liveplay\/cart\/\d+\.\d+\/name$/.test(g.address)),
       `${got.length}: ${short(got.map(g => g.address))}`);
    got = await all(lt, '/liveplay/bus/*/send/*/tap');
    ok('...a bus\'s sends', got.length >= 1 && got.every(g => g.args[0]?.value === 'post'), short(got.map(g => `${g.address}=${g.args[0]?.value}`)));
    got = await all(lt, '/liveplay/{showmode,locale,version}');
    ok('...and the leaves without a target', got.length === 3, short(got.map(g => g.address)));
    got = await all(lt, '/liveplay/bus/*/mute', [I(0)]);
    const muted = (await busList()).filter(b => b.mute).map(b => b.name);
    ok('a pattern writes one kind of leaf on every bus, each bus once, and answers each',
       muted.length === 0 && got.length >= 4 && got.length === new Set(got.map(g => g.address)).size && got.every(g => g.args[0]?.value === 0),
       `${muted.join(', ')} still muted; ${short(got.map(g => `${g.address}=${g.args[0]?.value}`))}`);
    j = reply(await lt.ask('/liveplay/cue/2/{name,color}', [S('x')]));
    ok('...but never two kinds at once', j.status === 'error' && /more than one kind of value/.test(j.data?.message), short(j));
    j = reply(await lt.ask('/liveplay/cue/*/transport', [S('x')]));
    ok('...nor a read-only one', j.status === 'error' && /read-only/.test(j.data?.message), short(j));
    j = reply(await lt.ask('/liveplay/meter/bus/*/peak'));
    ok('meters only by a pattern that names them, and not yet (WP10)', j.status === 'error' && /WP10/.test(j.data?.message), short(j));
    const wide = '/liveplay/{cue,cart}/*/{name,color,id,type,transport,playing,paused,elapsed,remaining,progress,duration,volume}';
    got = await all(lt, wide, [], 1500);
    const u = await H.udp();
    j = reply(await u.ask(wide));
    ok(`a pattern reads at most 256 values over UDP; over TCP it is answered (${got.length} values)`,
       got.length > 150 && got.every(g => !g.address.startsWith('/liveplay/reply/')) &&
       j.status === 'error' && /more than 256 values/.test(j.data?.message), short(j));
    got = await all(lt, '/liveplay/cart/*/volume');
    ok('an empty cart\'s volume is passed over by a pattern…', got.length === 1 && got[0].address === '/liveplay/cart/1.1/volume',
       short(got.map(g => g.address)));
    j = reply(await lt.ask('/liveplay/cart/1.2/volume'));
    ok('…and named, says why', j.status === 'error' && /cart 1\.2 is empty/.test(j.data?.message), short(j));

    // ---- The queries, against REST ----
    await post('/api/transport/stop_all', { fade_ms: 0 });
    await rest('/api/preview', { method: 'DELETE' });
    await sleep(300);
    const query = async (c, address) => { const x = await c.ask(address); return { m: x, j: x ? reply(x) : {} }; };
    for (const [address, route] of [['/liveplay/state', '/api/state/summary'], ['/liveplay/buses', '/api/buses'],
                                    ['/liveplay/cart/pages', '/api/cart/pages'], ['/liveplay/tabs', '/api/project/tabs'],
                                    ['/liveplay/health', '/api/health']]) {
      const { m: qm, j: qj } = await query(lt, address);
      const direct = (await rest(route)).body;
      ok(`${address} answers what ${route} does`, qm?.address === '/liveplay/reply/' + address.slice('/liveplay/'.length) &&
         qj.status === 'ok' && JSON.stringify(canon(qj.data)) === JSON.stringify(canon(direct)), short(qj, 160));
    }
    let q = await query(lt, '/liveplay/engine/stats');
    const stats = (await rest('/api/engine/stats')).body;
    ok('/liveplay/engine/stats answers what /api/engine/stats does (its keys: the numbers move)',
       q.j.status === 'ok' && JSON.stringify(Object.keys(q.j.data || {}).sort()) === JSON.stringify(Object.keys(stats).sort()), short(q.j));
    q = await query(lt, '/liveplay/cuelist');
    const flat = [...(await restNow().items()).byUuid.values()].filter(i => i.number !== '')
      .map(i => ({ number: i.number, id: i.uuid, name: i.displayName ?? '', type: i.type ?? '', color: i.color ?? '', duration: trimmed(i) }));
    ok('/liveplay/cuelist is the playlist, flattened', q.j.status === 'ok' && JSON.stringify(canon(q.j.data)) === JSON.stringify(canon(flat)),
       `${short(q.j.data)} / ${short(flat)}`);
    q = await query(lt, '/liveplay/whoami');
    const who = (await rest('/api/whoami')).body;
    ok('/liveplay/whoami is this client: REST\'s keys for it, and its session', q.j.status === 'ok' &&
       q.j.data?.clientIp === who.clientIp && q.j.data?.isLocal === who.isLocal && q.j.data?.transport === 'tcp' &&
       q.j.data?.role === 'control' && q.j.data?.connected === false && q.j.data?.login === false, short(q.j));
    q = await query(u, '/liveplay/whoami');
    ok('...and over UDP, says so', q.j.data?.transport === 'udp', short(q.j));
    j = reply(await lt.ask('/liveplay/state', [I(1)]));
    ok('a query takes no arguments', j.status === 'error' && /takes no arguments/.test(j.data?.message), short(j));

    // Leave the show as the tunnel's section expects it.
    await post('/api/ui/locale', { locale: localeAtStart || 'en' });
    await post('/api/master/channels/0/gain', { db: 0 });
    await rest(`/api/buses/${bus.id}`, { method: 'PATCH', body: { sends: [], output: { type: 'bus', target: masterId } } });
    await reset(true);

    // ---- 3. Every tunnel route ----------------------------------------------------------------------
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

    // ---- 4. Every excluded route, refused ---------------------------------------------------------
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

// Generator for the OSC parity coverage matrix in OSC_DEV_GUIDE.md §5.3 (a readable planning view).
// Usage: node docs/osc/_gen-parity-matrix.mjs . > matrix.md
// Asserts that every entry of docs-site/public/api/reference.json is classified. Since WP0 the authoritative
// classification is docs-site/public/api/osc.json, enforced by docs-site/scripts/check-osc-map.mjs; this
// script seeded it and is kept only to render the table.
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';

const root = process.argv[2];
const ref = JSON.parse(readFileSync(resolve(root, 'docs-site/public/api/reference.json'), 'utf8'));

// class: C = curated address(es); T = tunnel only (/liveplay/api); X = excluded (reason);
//        I = internal to the bridge (consumed, not exposed); N = generic notify forward only;
//        D = deferred (rendered for C entries whose rel is 'later').
// rel:   v1 | later
const C = (osc, args, fb, rel = 'v1') => ({ cls: 'C', osc, args, fb, rel });
const T = (note = '', rel = 'v1') => ({ cls: 'T', osc: '`/liveplay/api`', args: '`,ss[s]` method path [json]', fb: '`/liveplay/reply/api` JSON' + (note ? `; ${note}` : ''), rel });
const X = (why) => ({ cls: 'X', osc: '—', args: '—', fb: why, rel: '—' });
const I = (why) => ({ cls: 'I', osc: '—', args: '—', fb: why, rel: 'v1' });
const N = (extra = '', rel = 'v1') => ({ cls: 'N', osc: '`/liveplay/notify/<op>`' + (extra ? `; ${extra}` : ''), args: '`,s` json', fb: 'push to subscribers', rel });

const ADMIN = 'Administrator route; outside API-token parity (D-02)';
const TOKFS = 'API tokens may not reach it (filesystem / binary transfer); outside parity (D-02)';
const TOKPERSON = 'API tokens may not reach it (belongs to a person); outside parity (D-02)';
const CONN = 'Per-WebSocket-connection state; no OSC meaning';

const map = {
  // ---- Server and authentication
  'GET /api/health': C('`/liveplay/health`', 'none', '`/liveplay/reply/health` JSON'),
  'GET /api/whoami': C('`/liveplay/whoami`', 'none', '`/liveplay/reply/whoami` JSON'),
  'GET /api/clients': X(ADMIN),
  'GET /api/auth/status': T(),
  'POST /api/auth/login': X('Exchanges a password; OSC authenticates with `/liveplay/connect ,s <API token>` instead'),
  'GET /api/auth/me': T(),
  'PUT /api/auth/me/avatar': X(TOKPERSON),
  'DELETE /api/auth/me/avatar': X(TOKPERSON),
  'POST /api/auth/logout_all': X(TOKPERSON),
  'PATCH /api/auth/required': X(TOKPERSON),
  'GET /api/users': X(ADMIN), 'POST /api/users': X(ADMIN), 'PATCH /api/users/<string>': X(ADMIN),
  'DELETE /api/users/<string>': X(ADMIN), 'GET /api/users/export': X(ADMIN), 'POST /api/users/import': X(ADMIN),
  'GET /api/tokens': X(ADMIN), 'POST /api/tokens': X(ADMIN), 'PATCH /api/tokens/<string>': X(ADMIN), 'DELETE /api/tokens/<string>': X(ADMIN),
  // ---- Configuration and preferences
  'GET /api/prefs': X(TOKPERSON), 'PATCH /api/prefs': X(TOKPERSON),
  'GET /api/server/config': X(ADMIN + '; OSC settings themselves are edited in Settings > OSC'),
  'PATCH /api/server/config': X(ADMIN),
  'GET /api/ui/showmode': C('`/liveplay/showmode`', 'none (read)', '`,i` 0/1 on same address'),
  'POST /api/ui/showmode': C('`/liveplay/showmode`; `/liveplay/showmode/toggle`', '`,i` 0/1; toggle: trigger', 'same address'),
  'GET /api/ui/locale': C('`/liveplay/locale`', 'none (read)', '`,s` on same address'),
  'POST /api/ui/locale': C('`/liveplay/locale`', '`,s` locale', 'same address'),
  // ---- Transport and selection
  'GET /api/state/summary': C('`/liveplay/state`', 'none', '`/liveplay/reply/state` JSON (the summary); also feeds every state leaf'),
  'POST /api/transport/go': C('`/liveplay/go`', 'trigger', 'none (state leaves change)'),
  'GET /api/transport/go': C('`/liveplay/go`', 'trigger', 'none (same as POST)'),
  'POST /api/transport/stop_all': C('`/liveplay/stop_all`; `/liveplay/stop_all/cut`', 'trigger; keyed `,sf fade <s>`', 'none'),
  'POST /api/transport/stop_current': C('`/liveplay/stop_current`; `/liveplay/stop_current/cut`', 'trigger; keyed `,sf fade <s>`', 'none'),
  'POST /api/transport/panic': C('`/liveplay/panic`', 'trigger', 'none'),
  'GET /api/selection': C('`/liveplay/selection/{id,number,name}`', 'none (read)', '`,s` on same address'),
  'POST /api/selection': C('`/liveplay/cue/<cue>/select`; `/liveplay/select/{next,previous}`; `/liveplay/select/step`; `/liveplay/selection/clear`', 'triggers; step `,i` delta (+ keyed `,ss scope show`)', '`/liveplay/selection/*`'),
  'POST /api/transport/arm_selected': C('`/liveplay/cue/selected/arm`', 'trigger', '`/liveplay/next/*`'),
  'GET /api/transport/arm_selected': C('`/liveplay/cue/selected/arm`', 'trigger', 'same as POST'),
  'POST /api/transport/play_selected': C('`/liveplay/cue/selected/play`', 'trigger', 'cue leaves'),
  'GET /api/transport/play_selected': C('`/liveplay/cue/selected/play`', 'trigger', 'same as POST'),
  'POST /api/transport/pause_toggle': C('`/liveplay/pause_toggle`', 'trigger', 'cue leaves'),
  'GET /api/transport/pause_toggle': C('`/liveplay/pause_toggle`', 'trigger', 'same as POST'),
  'POST /api/transport/play_index': C('`/liveplay/cue/<n.n>/play`', 'trigger', 'cue leaves'),
  'POST /api/transport/cart/<int>/play': C('`/liveplay/cart/slot/<slot>/play`', 'trigger', 'cart leaves'),
  'GET /api/transport/cart/<int>/play': C('`/liveplay/cart/slot/<slot>/play`', 'trigger', 'same as POST'),
  'POST /api/transport/cart/<int>/stop': C('`/liveplay/cart/slot/<slot>/stop`; `/stop/cut`', 'trigger; keyed `,sf fade <s>`', 'cart leaves'),
  'POST /api/transport/cart/<int>/<int>/play': C('`/liveplay/cart/{<p.c>,page/<p>/<c>}/play`', 'trigger', 'cart leaves'),
  'GET /api/transport/cart/<int>/<int>/play': C('`/liveplay/cart/{<p.c>,page/<p>/<c>}/play`', 'trigger', 'same as POST'),
  'POST /api/transport/cart/<int>/<int>/stop': C('`/liveplay/cart/{<p.c>,page/<p>/<c>}/stop`', 'trigger; keyed `,sf fade <s>`', 'cart leaves'),
  // ---- Projects
  'GET /api/project': T('large: use TCP'),
  'GET /api/project/header': C('`/liveplay/project/{name,open,loading,version}`', 'none (read)', 'same address'),
  'GET /api/project/items': C('`/liveplay/cuelist`', 'none', '`/liveplay/reply/cuelist` JSON (flattened: number, id, name, type, color, duration); large: TCP'),
  'GET /api/project/progress': C('`/liveplay/project/progress`', 'none (read)', '`,f` 0..1 on same address'),
  'POST /api/project/load': C('`/liveplay/project/load`', '`,s` server path', '`/liveplay/reply/project/load` ok/error'),
  'POST /api/project/close': C('`/liveplay/project/close`', 'trigger', 'ok/error reply'),
  'POST /api/project/save': C('`/liveplay/project/save`; `/liveplay/project/save_as`', 'trigger; save_as `,s` path', 'ok/error reply'),
  'PUT /api/project/document': T('large: use TCP'),
  'POST /api/project/repair': T(),
  'PATCH /api/project/settings': C('`/liveplay/project/setting/<key>`', 'value of the key\'s type', 'same address (read from header)'),
  // ---- Playlist items and carts
  'POST /api/project/items': T(),
  'PATCH /api/project/items/<string>': C('`/liveplay/cue/<cue>/{name,color,volume}`; other fields tunnel', '`,s` / `,s` / `,f` dB', 'same address'),
  'DELETE /api/project/items/<string>': T(),
  'POST /api/project/items/reorder': T(),
  'POST /api/project/items/<string>/play': C('`/liveplay/cue_id/<uuid>/play`', 'trigger', 'cue leaves'),
  'GET /api/project/items/<string>/play': C('`/liveplay/cue_id/<uuid>/play`', 'trigger', 'same as POST'),
  'POST /api/project/items/by-index/<path>': C('`/liveplay/cue/<n.n>/play`', 'trigger', 'cue leaves'),
  'GET /api/project/items/by-index/<path>': C('`/liveplay/cue/<n.n>/play`', 'trigger', 'same as POST'),
  'POST /api/project/items/<string>/stop': C('`/liveplay/cue/<cue>/stop`; `/stop/cut`', 'trigger; keyed `,sf fade <s>`', 'cue leaves'),
  'POST /api/project/items/<string>/pause': C('`/liveplay/cue/<cue>/pause`', 'trigger', 'cue leaves'),
  'POST /api/project/items/<string>/resume': C('`/liveplay/cue/<cue>/resume`', 'trigger', 'cue leaves'),
  'POST /api/project/items/<string>/seek': C('`/liveplay/cue/<cue>/seek`', '`,f` seconds (value address)', 'cue time leaves'),
  'POST /api/project/cart': C('`/liveplay/cart/slot/<slot>/bind`', '`,s` cue number or uuid', 'cart leaves'),
  'GET /api/cart/pages': C('`/liveplay/cart/pages`', 'none', '`/liveplay/reply/cart/pages` JSON'),
  'GET /api/project/tabs': C('`/liveplay/tabs`', 'none', '`/liveplay/reply/tabs` JSON'),
  'PUT /api/project/tabs': T(),
  'GET /api/project/cart-keys': T(), 'PUT /api/project/cart-keys': T(),
  'DELETE /api/project/cart/<int>': C('`/liveplay/cart/slot/<slot>/clear`', 'trigger', 'cart leaves'),
  // ---- Audio devices and engine cues (low level)
  'GET /api/devices': T(), 'POST /api/devices/open': T(), 'POST /api/devices/close': T(),
  'GET /api/cues': T('engine-level ids'), 'POST /api/cues': T('engine-level'), 'GET /api/cues/<string>': T('engine-level'),
  'DELETE /api/cues/<string>': T('engine-level'), 'POST /api/cues/<string>/play': T('engine-level; project cues use `/liveplay/cue/…`'),
  'POST /api/cues/<string>/stop': T('engine-level'), 'POST /api/cues/<string>/gain': T('engine-level; see `/liveplay/cue/<cue>/gain`'),
  'POST /api/cues/<string>/fade': T('engine-level'), 'POST /api/cues/<string>/ltc': T('engine-level'),
  // ---- Master and preview
  'POST /api/master/ceiling': C('`/liveplay/master/ceiling`', '`,f` dB', 'none: write-only, the API has no read'),
  'GET /api/master/gain': C('`/liveplay/master/gain`; `/liveplay/master/fader`', 'none (read)', '`,f` dB / `,f` 0..1'),
  'POST /api/master/gain': C('`/liveplay/master/gain`; `/gain/+`; `/gain/-`; `/liveplay/master/fader`', '`,f` dB; `,f` delta dB; `,f` 0..1', 'same addresses'),
  'GET /api/master/limiter': C('`/liveplay/master/limiter`', 'none (read)', '`,i` 0/1'),
  'POST /api/master/limiter': C('`/liveplay/master/limiter`; `/limiter/toggle`', '`,i` 0/1; trigger', 'same address'),
  'GET /api/master/channels/<int>/gain': C('`/liveplay/master/channel/<out>/trim`', 'none (read)', '`,f` dB'),
  'POST /api/master/channels/<int>/gain': C('`/liveplay/master/channel/<out>/trim`', '`,f` dB', 'same address'),
  'GET /api/preview': C('`/liveplay/preview/{active,id,number}`', 'none (read)', 'same address'),
  'POST /api/preview': C('`/liveplay/cue/<cue>/preview`', 'trigger; keyed `,sf from <s>`', '`/liveplay/preview/*`'),
  'DELETE /api/preview': C('`/liveplay/preview/stop`', 'trigger', '`/liveplay/preview/*`'),
  'POST /api/preview/mono': C('`/liveplay/preview/mono`; `/mono/toggle`', '`,i` 0/1; trigger', 'same address'),
  'POST /api/monitor/mono': C('`/liveplay/preview/mono` (alias route)', '`,i` 0/1', 'same address'),
  // ---- Buses, DSP and outputs
  'GET /api/buses': C('`/liveplay/buses`', 'none', '`/liveplay/reply/buses` JSON; also feeds bus leaves'),
  'GET /api/buses/<string>': C('`/liveplay/bus/<bus>/…` leaves; `/liveplay/bus_id/<id>/…`', 'none (read)', 'same addresses'),
  'POST /api/buses': T(),
  'PATCH /api/buses/<string>': C('`/liveplay/bus/<bus>/{name,color,gain,fader,mute,pan,output/type,output/target,send/<dest>/{level,fader,tap},dsp/…}`', 'per leaf (see address map)', 'same addresses; continuous leaves use live + settle (D-15)'),
  'DELETE /api/buses/<string>': T(),
  'POST /api/buses/<string>/pan': I('Live path of `/liveplay/bus/<bus>/pan` while it moves (D-15)'),
  'POST /api/buses/<string>/dsp': I('Live path of `/liveplay/bus/<bus>/dsp/…` while it moves (D-15)'),
  'POST /api/buses/<string>/pfl': C('`/liveplay/bus/<bus>/pfl`; `/pfl/toggle`', '`,i` 0/1; trigger', 'same address'),
  'POST /api/buses/pfl/clear': C('`/liveplay/pfl/clear`', 'trigger', 'bus pfl leaves'),
  'GET /api/outputs': X(ADMIN), 'PUT /api/outputs': X(ADMIN),
  // ---- Low-level mixer and routing
  'GET /api/mixers': T('engine-level'), 'POST /api/mixers': T('engine-level'), 'DELETE /api/mixers/<string>': T('engine-level'),
  'POST /api/mixers/<string>/gain': I('Live path of `/liveplay/bus/<bus>/gain` and `/fader` while they move (D-15); also tunnel'),
  'POST /api/mixers/<string>/mute': T('engine-level; buses use `/liveplay/bus/<bus>/mute`'),
  'POST /api/routing/item_to_mixer': T('engine-level'), 'POST /api/routing/mixer_to_master': T('engine-level'),
  'POST /api/routing/master_to_device': T('engine-level'),
  'GET /api/engine/stats': C('`/liveplay/engine/stats`', 'none', '`/liveplay/reply/engine/stats` JSON'),
  // ---- Filesystem and media
  'GET /api/fs/list': X(TOKFS), 'POST /api/fs/mkdir': X(TOKFS), 'POST /api/upload': X(TOKFS), 'POST /api/copy_to_media': X(TOKFS),
  'GET /api/metadata': T(), 'GET /api/waveform/<string>': T('large: use TCP'), 'GET /api/waveform_path': T('large: use TCP'),
  'POST /api/waveform_generate': T(),
  'POST /api/project/export': X(TOKFS), 'GET /api/file/download': X(TOKFS), 'POST /api/project/import': X(TOKFS),
  'GET /static/<path>': X('Crow framework static files; not part of the control API'),
  'GET /api/media/missing': T(), 'POST /api/media/locate': X(TOKFS),
  // ---- Events
  'GET /api/events/plugins': T(), 'GET /api/events/connections': T(),
  'PUT /api/events/connections': X('API tokens may not change event connections (F-30); outside parity (D-02)'),
  'POST /api/events/test': T(), 'GET /api/events/jobs/<string>': T(), 'POST /api/events/options': T(), 'POST /api/events/discover': T(),
  // ---- WebSocket commands
  'ws:play': C('`/liveplay/cue/<cue>/play`', 'trigger', 'cue leaves'),
  'ws:stop': C('`/liveplay/cue/<cue>/stop`', 'trigger; keyed `,sf fade <s>`', 'cue leaves'),
  'ws:pause': C('`/liveplay/cue/<cue>/pause`', 'trigger', 'cue leaves'),
  'ws:resume': C('`/liveplay/cue/<cue>/resume`', 'trigger', 'cue leaves'),
  'ws:seek': C('`/liveplay/cue/<cue>/seek`', '`,f` seconds', 'cue time leaves'),
  'ws:stop_all': C('`/liveplay/stop_all`', 'trigger; keyed `,sf fade <s>`', 'none'),
  'ws:stop_current': C('`/liveplay/stop_current`', 'trigger; keyed `,sf fade <s>`', 'none'),
  'ws:go': C('`/liveplay/go`', 'trigger', 'none'),
  'ws:gain': C('`/liveplay/cue/<cue>/gain`', '`,f` dB (live, not saved)', 'none: write-only, nothing reports it'),
  'ws:fade': T('REST equivalent `POST /api/cues/<id>/fade`', 'v1'),
  'ws:set_next_item': C('`/liveplay/cue/<cue>/arm`; `/liveplay/next/clear`', 'trigger', '`/liveplay/next/*`'),
  'ws:set_selection': C('`/liveplay/cue/<cue>/select`; `/liveplay/selection/clear`', 'trigger', '`/liveplay/selection/*`'),
  'ws:select_step': C('`/liveplay/select/{next,previous}`; `/liveplay/select/step`', 'trigger; `,i` delta', '`/liveplay/selection/*`'),
  'ws:set_show_mode': C('`/liveplay/showmode`', '`,i` 0/1', 'same address'),
  'ws:set_locale': X(CONN + ' (display language of one window)'),
  'ws:set_meter_hz': C('`/liveplay/subscribe` rate argument', '`,si` pattern hz', 'equivalent: per-subscription rate'),
  'ws:set_analyser': C('`/liveplay/subscribe ,s /liveplay/meter/bus/<bus>/spectrum`', '`,s`', '`,b` 2×96 float32 (big-endian)', 'later'),
  'ws:bus_gain': C('`/liveplay/bus/<bus>/gain`', '`,f` dB', 'same address'),
  'ws:bus_mute': C('`/liveplay/bus/<bus>/mute`; `/mute/toggle`', '`,i` 0/1; trigger', 'same address'),
  'ws:bus_pfl': C('`/liveplay/bus/<bus>/pfl`; `/pfl/toggle`', '`,i` 0/1; trigger', 'same address'),
  'ws:ping': C('`/liveplay/ping`', 'any args', '`/liveplay/pong` with the same args'),
  'ws:set_view': X(CONN + ' (which tab a window shows, for following)'),
  // ---- Server frames
  'frame:playback_snapshot': I('Seeds the bridge state model on start and after reconnect'),
  'frame:meters': C('`/liveplay/meter/…`; cue `elapsed`/`remaining`/`progress` leaves and their `…/text`', '—', 'meter class (explicit opt-in) and time class'),
  'frame:cue_state': C('`/liveplay/cue/<cue>/{transport,playing,paused}`', '—', 'state class; also `/liveplay/notify/cue_state`'),
  'frame:analyser': C('`/liveplay/meter/bus/<bus>/spectrum`', '—', '`,b` blob', 'later'),
  'frame:analyser_subscribed': I('Acknowledgement consumed by the bridge'),
  'frame:pong': C('`/liveplay/pong`', '—', 'echo of ping args'),
  'frame:error': C('`/liveplay/reply/<address>`', '—', 'status error (D-19)'),
  'frame:doc_patch': N('every op below'),
};
// ---- doc_patch ops: every op is forwarded as /liveplay/notify/<op>; these also drive curated leaves.
const patchLeaves = {
  project_changed: '`/liveplay/project/*`, `/liveplay/cuelist/changed`; full resync of cue/cart/bus leaves',
  project_migrated: '', item_added: 'cue leaves; `/liveplay/cuelist/changed`', item_updated: 'cue leaves',
  item_removed: 'cue leaves; `/liveplay/cuelist/changed`', items_reordered: 'cue numbers; `/liveplay/cuelist/changed`',
  cart_slot_set: '`/liveplay/cart/slot/<slot>/*`', cart_slot_cleared: '`/liveplay/cart/slot/<slot>/*`',
  settings_patched: '`/liveplay/project/setting/<key>`', buses_patched: '`/liveplay/bus/<bus>/*`',
  outputs_changed: '`/liveplay/bus/<bus>/output/*` of rewired buses', bus_pfl_changed: '`/liveplay/bus/<bus>/pfl`',
  bus_pfl_cleared: '`/liveplay/bus/<bus>/pfl`', monitor_mono_changed: '`/liveplay/preview/mono`',
  preview_started: '`/liveplay/preview/*`', preview_stopped: '`/liveplay/preview/*`',
  master_gain_changed: '`/liveplay/master/{gain,fader}`', limiter_changed: '`/liveplay/master/limiter`',
  output_channel_gain_changed: '`/liveplay/master/channel/<out>/trim`', next_item_set: '`/liveplay/next/*`, `/liveplay/cue/<cue>/armed`',
  selection_changed: '`/liveplay/selection/*`, `/liveplay/cue/<cue>/selected`', show_mode_changed: '`/liveplay/showmode`',
  locale_changed: '`/liveplay/locale`', waveform_ready: '', waveform_failed: '',
  advance_pending: '`/liveplay/advance/{pending,from,due}`', event_fired: '', event_connections_changed: '',
  tabs_changed: '`/liveplay/tabs/changed`', cart_keys_changed: '',
};
const patchExcluded = {
  meter_hz_changed: X(CONN + ' (meter-rate acknowledgement)'),
  prefs_changed: X(TOKPERSON + ' (sent only to that person\'s sockets)'),
  client_views: X(CONN + ' (operators following windows)'),
  client_view_id: X(CONN),
};
for (const p of ref.websocket.patches) {
  map[`patch:${p.op}`] = patchExcluded[p.op] ?? N(patchLeaves[p.op] ?? '');
}

// ---- Completeness check (the same rule check-osc-map.mjs will enforce)
const rows = [];
const missing = [];
for (const e of ref.endpoints) for (const m of e.methods) {
  const k = `${m} ${e.path}`; if (!map[k]) missing.push(k);
  rows.push({ group: e.category, key: `\`${m} ${e.path}\``, title: e.title, auth: e.auth, tok: e.apiToken, ...map[k] });
}
for (const [kind, label] of [['commands', 'WebSocket commands'], ['events', 'WebSocket server frames'], ['patches', 'doc_patch operations']]) {
  for (const e of ref.websocket[kind]) {
    const id = kind === 'patches' ? e.op : e.type;
    const k = kind === 'commands' ? `ws:${id}` : kind === 'events' ? `frame:${id}` : `patch:${id}`;
    if (!map[k]) missing.push(k);
    rows.push({ group: label, key: `\`${k}\``, title: e.purpose, auth: '', tok: '', ...map[k] });
  }
}
const known = new Set(rows.map(r => r.key.replaceAll('`', '')));
const stale = Object.keys(map).filter(k => !known.has(k));
if (missing.length || stale.length) {
  console.error('UNCLASSIFIED:', missing, 'STALE:', stale); process.exit(1);
}

// ---- Render
const esc = s => String(s ?? '').replaceAll('|', '\\|');
const counts = {};
let out = '';
let group = '';
for (const r of rows) {
  if (r.cls === 'C' && r.rel === 'later') r.cls = 'D';   // osc.json status "deferred"
  counts[r.cls] = (counts[r.cls] ?? 0) + 1;
  if (r.group !== group) {
    group = r.group;
    out += `\n#### ${group}\n\n| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |\n|---|---|---|---|---|---|\n`;
  }
  out += `| ${r.key} | ${esc(r.osc)} | ${esc(r.args)} | ${esc(r.fb)} | ${r.cls} | ${r.rel} |\n`;
}
console.log(`<!-- generated from reference.json: ${rows.length} entries; ${Object.entries(counts).map(([k, v]) => `${k}=${v}`).join(' ')} -->`);
console.log(out);

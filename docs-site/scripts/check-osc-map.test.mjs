// Teeth-checks for check-osc-map.mjs (docs/osc/OSC_DEV_GUIDE.md §5.2): each breaks the real inputs in memory in
// one way and asserts the check fails with a message naming what broke. Read-only.
// Usage: node docs-site/scripts/check-osc-map.test.mjs
import assert from 'node:assert/strict';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { checkOscMap, loadInputs } from './check-osc-map.mjs';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '../..');
const real = await loadInputs(root);
const fresh = () => structuredClone(real);
const find = (map, address) => map.addresses.find(a => a.address === address);

const cases = [
  ['baseline: the committed map passes', () => fresh(), null],

  // The three teeth-checks the guide names.
  ['rule 1: a catalog entry deleted', () => {
    const x = fresh(); delete x.map.catalog['POST /api/transport/panic']; return x;
  }, /Rule 1: POST \/api\/transport\/panic is in reference\.json but not in osc\.json catalog/],
  ['rule 1: a route added to the reference but not classified', () => {
    const x = fresh();
    x.reference.endpoints.push({ methods: ['POST'], path: '/api/transport/fake', auth: 'Operator', apiToken: 'Yes' });
    return x;
  }, /Rule 1: POST \/api\/transport\/fake is in reference\.json but not in osc\.json catalog/],
  ['rule 6: a forbidden include in the plugin', () => {
    const x = fresh();
    x.isolatedSources.push(['server/src/plugins/osc/plugin.cpp', '#include <string>\n#include "liveplay/core/project_state.hpp"\n']);
    return x;
  }, /Rule 6: server\/src\/plugins\/osc\/plugin\.cpp:2 includes liveplay\/core\/project_state\.hpp/],

  // The remaining rules, one break each.
  ['rule 1: a stale catalog entry', () => {
    const x = fresh(); x.map.catalog['GET /api/gone'] = { status: 'tunnel' }; return x;
  }, /Rule 1: GET \/api\/gone is in osc\.json catalog but not in reference\.json/],
  ['rule 2: a curated key no address covers', () => {
    const x = fresh(); find(x.map, '/liveplay/panic').covers = ['POST /api/transport/go']; return x;
  }, /Rule 2: POST \/api\/transport\/panic is curated but no address covers it/],
  ['rule 2: an address covering a tunnel key', () => {
    const x = fresh(); find(x.map, '/liveplay/panic').covers.push('GET /api/project'); return x;
  }, /Rule 2: address \/liveplay\/panic covers GET \/api\/project, which is tunnel/],
  ['rule 2: a notify op nothing forwards', () => {
    const x = fresh(); const n = find(x.map, '/liveplay/notify/<op>');
    n.covers = n.covers.filter(k => k !== 'patch:event_fired'); return x;
  }, /Rule 2: patch:event_fired is notify but no address covers it/],
  ['rule 3: an excluded entry without a reason', () => {
    const x = fresh(); delete x.map.catalog['GET /api/clients'].reason; return x;
  }, /Rule 3: GET \/api\/clients is excluded but has no reason/],
  ['rule 3: a WebSocket tunnel entry without "via"', () => {
    const x = fresh(); delete x.map.catalog['ws:fade'].via; return x;
  }, /Rule 3: ws:fade is tunnel but is not an HTTP route/],
  ['rule 4: an admin route opened to the tunnel', () => {
    const x = fresh(); x.map.catalog['GET /api/users'] = { status: 'tunnel' }; return x;
  }, /Rule 4: GET \/api\/users is refused to API tokens by access_for\(\) \(prefix "\/api\/users"\)/],
  ['rule 4: a new admin prefix in access_for() whose route is not excluded', () => {
    const x = fresh();
    x.controlSource = x.controlSource.replace('if (path == "/api/clients")',
      'if (path.rfind("/api/osc", 0) == 0) return AuthGuard::Access::Admin;\n    if (path == "/api/clients")');
    x.reference.endpoints.push({ methods: ['GET'], path: '/api/osc/status', auth: 'Operator', apiToken: 'Yes' });
    x.map.catalog['GET /api/osc/status'] = { status: 'tunnel' };
    return x;
  }, /Rule 4: GET \/api\/osc\/status is refused to API tokens by access_for\(\) \(prefix "\/api\/osc"\)/],
  ['rule 4: a token-forbidden route per reference.json left in the tunnel', () => {
    const x = fresh(); x.map.catalog['PUT /api/events/connections'] = { status: 'tunnel' }; return x;
  }, /Rule 4: PUT \/api\/events\/connections is "Operator", API token "No \(403\)"/],
  ['rule 4: access_for() no longer parseable', () => {
    const x = fresh(); x.controlSource = x.controlSource.replace('static AuthGuard::Access access_for(', 'static AuthGuard::Access renamed_access('); return x;
  }, /Rule 4: cannot find access_for\(\)/],
  ['rule 5: an address outside /liveplay/', () => {
    const x = fresh(); find(x.map, '/liveplay/panic').address = '/panic'; return x;
  }, /Rule 5: address "\/panic" is not under \/liveplay\//],
  ['rule 5: a forbidden character', () => {
    const x = fresh(); find(x.map, '/liveplay/panic').address = '/liveplay/pan,ic'; return x;
  }, /Rule 5: address \/liveplay\/pan,ic: part "pan,ic"/],
  ['rule 5: a duplicate through a mirrored form', () => {
    const x = fresh();
    x.map.addresses.push({ ...find(x.map, '/liveplay/cue/<cue>/pause'), address: '/liveplay/cue_id/<uuid>/pause' });
    return x;
  }, /Rule 5: duplicate address \/liveplay\/cue_id\/<uuid>\/pause/],
  ['rule 5: a literal that a placeholder already matches', () => {
    // The planning matrix wrote /liveplay/cue/selected/arm; <cue> already takes "selected".
    const x = fresh(); x.map.addresses.push({ ...find(x.map, '/liveplay/cue/<cue>/arm'), address: '/liveplay/cue/selected/arm' }); return x;
  }, /Rule 5: addresses \/liveplay\/cue\/<cue>\/arm and \/liveplay\/cue\/selected\/arm can match the same concrete address/],
  ['rule 5: a single-target verb without "single" (D-12)', () => {
    const x = fresh(); delete find(x.map, '/liveplay/cue/<cue>/play').single; return x;
  }, /Rule 5: address \/liveplay\/cue\/<cue>\/play is a single-target verb \(D-12\)/],
  ['rule 5: an undeclared placeholder', () => {
    const x = fresh(); find(x.map, '/liveplay/panic').address = '/liveplay/panic/<level>'; return x;
  }, /Rule 5: address \/liveplay\/panic\/<level>: placeholder <level> is not declared/],

  // Rule 7: the show settings, held to the server's settings_registry().
  ['rule 7: a setting the server registers that osc.json leaves out', () => {
    const x = fresh(); delete x.map.settings.stopAllFiresEvents; return x;
  }, /Rule 7: show setting stopAllFiresEvents \(Bool\) is in settings_registry\(\) but neither/],
  ['rule 7: a new setting in the registry', () => {
    const x = fresh();
    x.projectSource = x.projectSource.replace('{"autoSave",', '{"autoStop",                      {SettingKind::Bool}},\n        {"autoSave",');
    return x;
  }, /Rule 7: show setting autoStop \(Bool\) is in settings_registry\(\)/],
  ['rule 7: a setting given the wrong type', () => {
    const x = fresh(); x.map.settings.stopAllFadeMs.type = 'float'; return x;
  }, /Rule 7: show setting stopAllFadeMs is Integer in settings_registry\(\), so its type is int/],
  ['rule 7: an enum whose values drifted', () => {
    const x = fresh(); x.map.settings.goContinuesFrom.values = ['earliest']; return x;
  }, /Rule 7: show setting goContinuesFrom takes \["earliest","latest"\]/],
  ['rule 7: a clamp that drifted', () => {
    const x = fresh(); x.projectSource = x.projectSource.replace("{SettingKind::Integer, 0.0, 60'000.0}", "{SettingKind::Integer, 0.0, 30'000.0}"); return x;
  }, /Rule 7: show setting stopAllFadeMs is clamped to 0\.\.30000/],
  ['rule 7: a setting the server doesn\'t have', () => {
    const x = fresh(); x.map.settings.madeUp = { type: 'bool' }; return x;
  }, /Rule 7: osc.json names show setting madeUp, which settings_registry\(\) doesn't have/],
  ['rule 7: the registry no longer readable', () => {
    const x = fresh(); x.projectSource = x.projectSource.replace('settings_registry()', 'renamed_registry()'); return x;
  }, /Rule 7: settings_registry\(\) was not found/],
];

let failed = 0;
for (const [name, make, expected] of cases) {
  try {
    const { errors } = checkOscMap(make());
    if (expected === null) assert.deepEqual(errors, [], 'expected no errors');
    else assert(errors.some(e => expected.test(e)), `expected an error matching ${expected}; got:\n    ${errors.join('\n    ') || '(none)'}`);
    console.log(`ok   ${name}`);
  } catch (e) {
    failed++;
    console.log(`FAIL ${name}\n     ${e.message}`);
  }
}
console.log(`${cases.length - failed}/${cases.length} passed`);
if (failed) process.exit(1);

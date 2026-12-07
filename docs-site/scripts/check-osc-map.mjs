// OSC parity contract check (docs/osc/OSC_DEV_GUIDE.md §5.2). Read-only; no application behavior is exercised.
// Holds docs-site/public/api/osc.json to the API catalog (reference.json), to the server's access rules, and to
// the OSC plugin's isolation rule. Usage: node docs-site/scripts/check-osc-map.mjs [--reference <file>] [--map <file>]
import { readFile, readdir } from 'node:fs/promises';
import { dirname, resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

export const STATUSES = ['curated', 'tunnel', 'excluded', 'internal', 'notify', 'deferred'];
const NEEDS_REASON = new Set(['excluded', 'internal', 'deferred']);
// A key an address may cover. A notify key is forwarded as /liveplay/notify/<op> and may also feed leaves.
const COVERABLE = new Set(['curated', 'internal', 'notify']);
export const KINDS = ['leaf', 'trigger', 'value', 'query', 'session', 'tunnel', 'out'];
const TYPES = ['float', 'int', 'bool', 'string', 'enum', 'any'];
const CLASSES = ['state', 'time', 'meter'];
const PARAM_TYPES = ['float', 'int', 'bool', 'string'];
// D-12: these refuse a pattern that matches more than one target (§3.3).
export const SINGLE_VERBS = ['play', 'arm', 'select', 'preview', 'seek', 'bind'];
export const SINGLE_ADDRESSES = ['/liveplay/project/load', '/liveplay/api'];
// §2 isolation rule: the OSC library and plugin reach LivePlay only through the ApiClient interface.
export const ISOLATED_DIRS = ['server/include/liveplay/osc', 'server/src/osc', 'server/src/plugins/osc'];
const FORBIDDEN_INCLUDE = /^[ \t]*#[ \t]*include[ \t]*[<"]((?:liveplay\/(?:core|audio|net)\/|crow)[^>"]*)[>"]/gm;
const KEY_FIELDS = {
  leaf: { required: ['type', 'class', 'writable'], allowed: ['unit', 'values', 'continuous', 'field', 'doc'] },
  trigger: { required: [], allowed: ['params', 'single', 'doc'] },
  value: { required: ['args'], allowed: ['unit', 'params', 'single', 'continuous', 'doc'] },
  query: { required: [], allowed: ['doc'] },
  session: { required: ['args'], allowed: ['doc'] },
  tunnel: { required: ['args'], allowed: ['single', 'doc'] },
  out: { required: ['args'], allowed: ['class', 'doc'] },
};
const COMMON_FIELDS = ['address', 'kind', 'handler', 'covers', 'since'];
const OSC_FORBIDDEN = /[ #*,/?[\]{}]/;   // OSC 1.0: printable ASCII except these
const LITERAL = /^[A-Za-z0-9_.+-]+$/;
const ARGS = /^(?:any|[ifsb]*(?:\[[ifsb]+\])?)$/;
const HANDLER = /^[a-z]+(?:\.[a-z_]+)+$/;
const SEMVER = /^\d+\.\d+\.\d+$/;

/** Every key reference.json defines, in catalog order: "METHOD /path", "ws:<type>", "frame:<type>", "patch:<op>". */
export function referenceKeys(reference) {
  const keys = [];
  for (const e of reference.endpoints) for (const m of e.methods) keys.push(`${m} ${e.path}`);
  for (const e of reference.websocket.commands) keys.push(`ws:${e.type}`);
  for (const e of reference.websocket.events) keys.push(`frame:${e.type}`);
  for (const e of reference.websocket.patches) keys.push(`patch:${e.op}`);
  return keys;
}

const isHttp = key => /^[A-Z]+ \//.test(key);

// Preserve quoted strings while removing comments (as check-api-reference.mjs does).
export const stripComments = text => text.replace(/"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\/\/[^\n]*|\/\*[\s\S]*?\*\//g,
  match => match.startsWith('//') || match.startsWith('/*') ? match.replace(/[^\n]/g, ' ') : match);

function functionBody(source, signature) {
  const start = source.indexOf(signature);
  if (start < 0) return null;
  const open = source.indexOf('{', start);
  let depth = 0;
  for (let i = open; i < source.length; i++) {
    if (source[i] === '{') depth++;
    else if (source[i] === '}' && --depth === 0) return source.slice(open, i + 1);
  }
  return null;
}

/**
 * The paths the server refuses to an API token: access_for() rules returning Admin, and api_token_forbidden()
 * rules returning true. Each rule is { kind: 'exact' | 'prefix', path, from }.
 */
export function accessRules(controlSource) {
  const source = stripComments(controlSource);
  const sets = [
    ['access_for()', 'static AuthGuard::Access access_for(', /return\s+AuthGuard::Access::Admin\s*;/],
    ['api_token_forbidden()', 'static bool api_token_forbidden(', /return\s+true\s*;/],
  ];
  const rules = [];
  const problems = [];
  for (const [from, signature, returns] of sets) {
    const body = functionBody(source, signature);
    if (!body) { problems.push(`Rule 4: cannot find ${from} in server/src/net/control_server.cpp`); continue; }
    let found = 0;
    for (const m of body.matchAll(/if\s*\(([^;]*?)\)\s*(return[^;]*;)/g)) {
      if (!returns.test(m[2])) continue;
      const cond = m[1];
      const exact = [...cond.matchAll(/\bpath\s*==\s*"([^"]+)"/g)].map(x => ({ kind: 'exact', path: x[1], from }));
      const prefix = [...cond.matchAll(/\bpath\.rfind\(\s*"([^"]+)"\s*,\s*0\s*\)\s*==\s*0/g)].map(x => ({ kind: 'prefix', path: x[1], from }));
      if (!exact.length && !prefix.length) problems.push(`Rule 4: unrecognised condition in ${from}: if (${cond.trim()}); teach check-osc-map.mjs to read it`);
      rules.push(...exact, ...prefix);
      found += exact.length + prefix.length;
    }
    if (!found) problems.push(`Rule 4: no rules parsed from ${from}; the check would be toothless`);
  }
  return { rules, problems };
}

function parts(address) { return address.split('/').slice(1); }

function overlaps(a, b, placeholders) {
  const pa = parts(a), pb = parts(b);
  const restA = pa.findIndex(p => placeholders[p]?.rest), restB = pb.findIndex(p => placeholders[p]?.rest);
  const n = restA >= 0 || restB >= 0 ? Math.min(...[restA, restB].filter(i => i >= 0)) : pa.length;
  if (restA < 0 && restB < 0 && pa.length !== pb.length) return false;
  if (restA >= 0 && pb.length <= restA) return false;
  if (restB >= 0 && pa.length <= restB) return false;
  for (let i = 0; i < n; i++) {
    const x = pa[i], y = pb[i];
    if (x === y) continue;
    const px = placeholders[x], py = placeholders[y];
    if (px && py) return false;  // different placeholders at one position are treated as distinct
    if (px && new RegExp(`^(?:${px.pattern})$`).test(y)) continue;
    if (py && new RegExp(`^(?:${py.pattern})$`).test(x)) continue;
    return false;
  }
  return true;
}

/** Runs every §5.2 rule. Returns { errors: string[], summary: string[] }. Never throws on bad input. */
/**
 * The show settings the server's settings_registry() (project_state.cpp) knows: key → { kind, min, max, allowed }.
 * Read from lines of the form `{"key", {SettingKind::Kind, min, max, {"a", "b"}}}`. `problems` names what can't be read.
 */
export function settingsRegistry(projectSource) {
  const problems = [];
  const text = stripComments(projectSource ?? '');
  const start = text.indexOf('settings_registry()');
  const open = start < 0 ? -1 : text.indexOf('kRegistry', start);
  const end = open < 0 ? -1 : text.indexOf('};', open);
  if (open < 0 || end < 0) return { registry: null, problems: ['Rule 7: settings_registry() was not found in project_state.cpp'] };
  const body = text.slice(open, end);
  const registry = {};
  const entry = /\{\s*"([A-Za-z][A-Za-z0-9_]*)"\s*,\s*\{\s*SettingKind::([A-Za-z]+)\s*(?:,\s*([-0-9.']+)\s*,\s*([-0-9.']+)\s*(?:,\s*\{([^}]*)\})?)?\s*\}\s*\}/g;
  for (const m of body.matchAll(entry)) {
    const num = x => (x === undefined ? undefined : Number(x.replace(/'/g, '')));
    const allowed = m[5] === undefined ? undefined : [...m[5].matchAll(/"([^"]*)"/g)].map(x => x[1]);
    registry[m[1]] = { kind: m[2], min: num(m[3]), max: num(m[4]), allowed };
  }
  // Every key followed by a kind, so an entry of a shape `entry` doesn't read is named rather than skipped.
  const listed = [...body.matchAll(/\{\s*"([A-Za-z][A-Za-z0-9_]*)"\s*,\s*\{\s*SettingKind::/g)].map(m => m[1]);
  for (const k of listed) if (!registry[k]) problems.push(`Rule 7: settings_registry() entry ${k} could not be read`);
  if (!Object.keys(registry).length) problems.push('Rule 7: settings_registry() lists no settings this check can read');
  return { registry, problems };
}

// What each registry kind is over OSC (osc.json "settings").
const SETTING_TYPES = { Bool: 'bool', Enum: 'enum', Integer: 'int', Number: 'float', StringOrNull: 'string', Ballistics: 'object', Derived: 'object' };

export function checkOscMap({ reference, map, controlSource, projectSource, isolatedSources = [] }) {
  const errors = [];
  const err = msg => errors.push(msg);
  const catalog = map?.catalog ?? {};
  const addresses = Array.isArray(map?.addresses) ? map.addresses : [];
  const placeholders = map?.placeholders ?? {};
  const forms = map?.forms ?? {};
  if (map?.version !== 1) err(`osc.json: version must be 1 (found ${JSON.stringify(map?.version)})`);
  if (!Array.isArray(map?.addresses)) err('osc.json: addresses must be an array');

  // Rule 1: the catalog lists exactly the reference's keys.
  const keys = referenceKeys(reference);
  const keySet = new Set(keys);
  for (const k of keys) if (!(k in catalog)) err(`Rule 1: ${k} is in reference.json but not in osc.json catalog`);
  for (const k of Object.keys(catalog)) if (!keySet.has(k)) err(`Rule 1: ${k} is in osc.json catalog but not in reference.json`);

  // Rule 3 (and status sanity): reasons, tunnel "via".
  for (const [k, v] of Object.entries(catalog)) {
    if (!STATUSES.includes(v?.status)) { err(`Rule 3: ${k} has status ${JSON.stringify(v?.status)}; expected one of ${STATUSES.join(', ')}`); continue; }
    if (NEEDS_REASON.has(v.status) && !(typeof v.reason === 'string' && v.reason.trim())) err(`Rule 3: ${k} is ${v.status} but has no reason`);
    if (v.status === 'tunnel' && !isHttp(k)) {
      const via = catalog[v.via];
      if (!v.via) err(`Rule 3: ${k} is tunnel but is not an HTTP route; name its REST equivalent in "via"`);
      else if (!isHttp(v.via) || !via || via.status === 'excluded') err(`Rule 3: ${k} tunnels via ${v.via}, which is not a reachable HTTP route in the catalog`);
    }
    if (v.status === 'notify' && !k.startsWith('patch:') && k !== 'frame:doc_patch') err(`Rule 3: ${k} is notify but only doc_patch operations are forwarded`);
  }

  // Rule 5: placeholders, forms, addresses.
  for (const [name, p] of Object.entries(placeholders)) {
    if (!/^<[a-z.]+>$/.test(name)) err(`Rule 5: placeholder ${name} must look like <name>`);
    try { new RegExp(`^(?:${p?.pattern})$`); } catch { err(`Rule 5: placeholder ${name} has an invalid pattern`); }
  }
  const usedPlaceholders = new Set();
  const checkTemplate = (address, where) => {
    if (typeof address !== 'string' || !address.startsWith('/liveplay/')) { err(`Rule 5: ${where} ${JSON.stringify(address)} is not under /liveplay/`); return false; }
    const ps = parts(address);
    let ok = true;
    ps.forEach((p, i) => {
      if (placeholders[p]) {
        usedPlaceholders.add(p);
        if (placeholders[p].rest && i !== ps.length - 1) { err(`Rule 5: ${where} ${address}: ${p} spans parts and must be last`); ok = false; }
      } else if (p.startsWith('<')) { err(`Rule 5: ${where} ${address}: placeholder ${p} is not declared`); ok = false; }
      else if (!p) { err(`Rule 5: ${where} ${address}: empty part`); ok = false; }
      else if (OSC_FORBIDDEN.test(p) || !LITERAL.test(p)) { err(`Rule 5: ${where} ${address}: part "${p}" has a character OSC forbids or this map does not allow`); ok = false; }
    });
    return ok;
  };
  for (const [canonical, mirrors] of Object.entries(forms)) {
    checkTemplate(canonical, 'form');
    for (const m of Array.isArray(mirrors) ? mirrors : []) checkTemplate(m, `form of ${canonical}:`);
  }

  const expanded = [];   // [concrete template, source address]
  for (const a of addresses) {
    const where = `address ${a?.address ?? JSON.stringify(a)}`;
    if (!checkTemplate(a?.address, 'address')) continue;
    for (const f of COMMON_FIELDS) if (!(f in a)) err(`Rule 5: ${where} lacks "${f}"`);
    const spec = KEY_FIELDS[a.kind];
    if (!spec) { err(`Rule 5: ${where} has kind ${JSON.stringify(a.kind)}; expected one of ${KINDS.join(', ')}`); continue; }
    for (const f of spec.required) if (!(f in a)) err(`Rule 5: ${where} (${a.kind}) lacks "${f}"`);
    for (const f of Object.keys(a)) if (!COMMON_FIELDS.includes(f) && !spec.required.includes(f) && !spec.allowed.includes(f)) err(`Rule 5: ${where} (${a.kind}) has unexpected field "${f}"`);
    if (a.kind === 'leaf') {
      if (!TYPES.includes(a.type)) err(`Rule 5: ${where} has type ${JSON.stringify(a.type)}`);
      if (!CLASSES.includes(a.class)) err(`Rule 5: ${where} has class ${JSON.stringify(a.class)}`);
      if (typeof a.writable !== 'boolean') err(`Rule 5: ${where}: writable must be true or false`);
      if (a.type === 'enum' && !(Array.isArray(a.values) && a.values.length)) err(`Rule 5: ${where} is an enum without values`);
      if (a.continuous && !a.writable) err(`Rule 5: ${where} is continuous but not writable`);
    }
    if (a.kind === 'out' && 'class' in a && !CLASSES.includes(a.class)) err(`Rule 5: ${where} has class ${JSON.stringify(a.class)}`);
    if ('args' in a && !(typeof a.args === 'string' && ARGS.test(a.args))) err(`Rule 5: ${where} has args ${JSON.stringify(a.args)}`);
    for (const [k, t] of Object.entries(a.params ?? {})) if (!PARAM_TYPES.includes(t)) err(`Rule 5: ${where}: keyed parameter ${k} has type ${JSON.stringify(t)}`);
    if (!(typeof a.handler === 'string' && HANDLER.test(a.handler))) err(`Rule 5: ${where} has handler ${JSON.stringify(a.handler)}; expected area.name`);
    if (!(typeof a.since === 'string' && SEMVER.test(a.since))) err(`Rule 5: ${where} has since ${JSON.stringify(a.since)}`);
    const verb = parts(a.address).at(-1);
    const mustBeSingle = SINGLE_VERBS.includes(verb) || SINGLE_ADDRESSES.includes(a.address);
    if (mustBeSingle && a.single !== true) err(`Rule 5: ${where} is a single-target verb (D-12) and must set "single": true`);
    if (!mustBeSingle && 'single' in a) err(`Rule 5: ${where} sets "single" but D-12 names only ${[...SINGLE_VERBS, ...SINGLE_ADDRESSES].join(', ')}`);

    expanded.push([a.address, a.address]);
    for (const [canonical, mirrors] of Object.entries(forms)) {
      if (a.address.startsWith(`${canonical}/`))
        for (const m of mirrors) expanded.push([m + a.address.slice(canonical.length), a.address]);
    }
  }
  for (const name of Object.keys(placeholders)) if (!usedPlaceholders.has(name)) err(`Rule 5: placeholder ${name} is declared but unused`);
  const seen = new Map();
  for (const [t, src] of expanded) {
    if (seen.has(t)) err(`Rule 5: duplicate address ${t} (from ${seen.get(t)} and ${src})`);
    else seen.set(t, src);
  }
  const templates = [...seen.keys()];
  for (let i = 0; i < templates.length; i++)
    for (let j = i + 1; j < templates.length; j++)
      if (overlaps(templates[i], templates[j], placeholders)) err(`Rule 5: addresses ${templates[i]} and ${templates[j]} can match the same concrete address`);

  // Rule 2: coverage.
  const covered = new Set();
  for (const a of addresses) {
    if (!Array.isArray(a?.covers)) { if (a && 'covers' in a) err(`Rule 2: address ${a.address}: covers must be an array`); continue; }
    if (!a.covers.length && ['leaf', 'trigger', 'value', 'query'].includes(a.kind)) err(`Rule 2: address ${a.address} covers nothing; every ${a.kind} must name the API it uses`);
    for (const k of a.covers) {
      covered.add(k);
      const st = catalog[k]?.status;
      if (!st) err(`Rule 2: address ${a.address} covers ${k}, which is not in the catalog`);
      else if (!COVERABLE.has(st)) err(`Rule 2: address ${a.address} covers ${k}, which is ${st} (only curated, internal and notify keys may be covered)`);
    }
  }
  for (const [k, v] of Object.entries(catalog)) {
    if ((v?.status === 'curated' || v?.status === 'notify') && !covered.has(k)) err(`Rule 2: ${k} is ${v.status} but no address covers it`);
  }

  // Rule 4: the tunnel deny-list (excluded HTTP keys) holds everything an API token may not reach.
  const { rules, problems } = accessRules(controlSource ?? '');
  problems.forEach(err);
  const denied = new Set();
  for (const k of keys.filter(isHttp)) {
    const path = k.slice(k.indexOf(' ') + 1);
    const rule = rules.find(r => r.kind === 'exact' ? path === r.path : path.startsWith(r.path));
    if (rule) {
      denied.add(k);
      if (catalog[k] && catalog[k].status !== 'excluded') err(`Rule 4: ${k} is refused to API tokens by ${rule.from} (${rule.kind} "${rule.path}") but osc.json has it as ${catalog[k].status}; it must be excluded`);
    }
  }
  for (const e of reference.endpoints) {
    const refused = e.auth === 'Administrator' || /^No\b/.test(String(e.apiToken));
    if (!refused) continue;
    for (const m of e.methods) {
      const k = `${m} ${e.path}`;
      denied.add(k);
      if (catalog[k] && catalog[k].status !== 'excluded') err(`Rule 4: ${k} is "${e.auth}", API token "${e.apiToken}" in reference.json but osc.json has it as ${catalog[k].status}; it must be excluded`);
    }
  }

  // Rule 7: the show settings /liveplay/project/setting/<key> takes are the server's, each with its type.
  const { registry, problems: settingProblems } = settingsRegistry(projectSource);
  settingProblems.forEach(err);
  const settings = map?.settings ?? {};
  const settingsExcluded = map?.settingsExcluded ?? {};
  if (registry) {
    for (const [k, r] of Object.entries(registry)) {
      const s = settings[k];
      if (!s && !(k in settingsExcluded)) { err(`Rule 7: show setting ${k} (${r.kind}) is in settings_registry() but neither in osc.json settings nor settingsExcluded`); continue; }
      if (s && k in settingsExcluded) err(`Rule 7: show setting ${k} is in both settings and settingsExcluded`);
      if (!s) {
        if (!(typeof settingsExcluded[k] === 'string' && settingsExcluded[k].trim())) err(`Rule 7: show setting ${k} is excluded without a reason`);
        continue;
      }
      if (r.kind === 'Relocated') { err(`Rule 7: show setting ${k} moved to the person's preferences; it belongs in settingsExcluded`); continue; }
      const want = SETTING_TYPES[r.kind];
      if (!want) { err(`Rule 7: show setting ${k} has kind ${r.kind}, which this check doesn't know`); continue; }
      if (s.type !== want) err(`Rule 7: show setting ${k} is ${r.kind} in settings_registry(), so its type is ${want}, not ${JSON.stringify(s.type)}`);
      if ((r.kind === 'StringOrNull') !== (s.nullable === true)) err(`Rule 7: show setting ${k}: nullable must be ${r.kind === 'StringOrNull'} (it is ${r.kind})`);
      if ((r.kind === 'Derived') !== (s.writable === false)) err(`Rule 7: show setting ${k}: ${r.kind === 'Derived' ? 'computed by the server, so "writable": false' : 'writable, so no "writable": false'}`);
      if (r.kind === 'Enum' && JSON.stringify(s.values) !== JSON.stringify(r.allowed)) err(`Rule 7: show setting ${k} takes ${JSON.stringify(r.allowed)}, but osc.json lists ${JSON.stringify(s.values)}`);
      if ((r.kind === 'Integer' || r.kind === 'Number') && (s.min !== r.min || s.max !== r.max)) err(`Rule 7: show setting ${k} is clamped to ${r.min}..${r.max}, but osc.json says ${s.min}..${s.max}`);
      for (const f of Object.keys(s)) if (!['type', 'values', 'min', 'max', 'nullable', 'writable', 'doc'].includes(f)) err(`Rule 7: show setting ${k} has unexpected field "${f}"`);
    }
    for (const k of [...Object.keys(settings), ...Object.keys(settingsExcluded)])
      if (!registry[k]) err(`Rule 7: osc.json names show setting ${k}, which settings_registry() doesn't have`);
  }
  for (const k of Object.keys(settings)) if (!/^[A-Za-z][A-Za-z0-9_]*$/.test(k)) err(`Rule 7: show setting ${k} can't be an address part`);

  // Rule 6: isolation.
  for (const [path, content] of isolatedSources) {
    const text = stripComments(content);
    for (const m of text.matchAll(FORBIDDEN_INCLUDE)) {
      const line = text.slice(0, m.index).split('\n').length;
      err(`Rule 6: ${path}:${line} includes ${m[1]}; the OSC library and plugin may only use the ApiClient interface (§2)`);
    }
  }

  const byStatus = {};
  for (const v of Object.values(catalog)) byStatus[v?.status] = (byStatus[v?.status] ?? 0) + 1;
  const byKind = {};
  for (const a of addresses) byKind[a?.kind] = (byKind[a?.kind] ?? 0) + 1;
  const summary = [
    `Catalog: ${Object.keys(catalog).length} entries (${Object.entries(byStatus).map(([s, n]) => `${s} ${n}`).join(', ')}); every reference.json key classified.`,
    `Addresses: ${addresses.length} entries (${Object.entries(byKind).map(([s, n]) => `${s} ${n}`).join(', ')}), ${templates.length} with mirrored forms; no duplicates or overlaps.`,
    `Tunnel deny-list: ${[...denied].length} HTTP routes refused to API tokens (${rules.length} rules from control_server.cpp), all excluded.`,
    `Isolation: ${isolatedSources.length} source file(s) under ${ISOLATED_DIRS.join(', ')}; no forbidden includes.`,
    `Show settings: ${Object.keys(settings).length} reachable as /liveplay/project/setting/<key>, ${Object.keys(settingsExcluded).length} excluded; all of settings_registry()'s ${Object.keys(registry ?? {}).length}, each with its type.`,
  ];
  return { errors, summary };
}

async function sourcesUnder(root, dir) {
  const result = [];
  let entries;
  try { entries = await readdir(resolve(root, dir), { withFileTypes: true }); } catch { return result; }
  for (const entry of entries) {
    const path = `${dir}/${entry.name}`;
    if (entry.isDirectory()) result.push(...await sourcesUnder(root, path));
    else if (/\.(cpp|hpp|h|cc|cxx|ipp|inl)$/.test(path)) result.push([path, await readFile(resolve(root, path), 'utf8')]);
  }
  return result;
}

/** Loads the real inputs from a repository checkout. */
export async function loadInputs(root, { referencePath, mapPath } = {}) {
  const read = path => readFile(resolve(root, path), 'utf8');
  const reference = JSON.parse(await read(referencePath ?? 'docs-site/public/api/reference.json'));
  const map = JSON.parse(await read(mapPath ?? 'docs-site/public/api/osc.json'));
  const controlSource = await read('server/src/net/control_server.cpp');
  const projectSource = await read('server/src/core/project_state.cpp');
  const isolatedSources = [];
  for (const dir of ISOLATED_DIRS) isolatedSources.push(...await sourcesUnder(root, dir));
  return { reference, map, controlSource, projectSource, isolatedSources };
}

if (process.argv[1] && import.meta.url === pathToFileURL(resolve(process.argv[1])).href) {
  const root = resolve(dirname(fileURLToPath(import.meta.url)), '../..');
  const arg = name => { const i = process.argv.indexOf(name); return i > 0 ? resolve(process.argv[i + 1]) : undefined; };
  const inputs = await loadInputs(root, { referencePath: arg('--reference'), mapPath: arg('--map') });
  const { errors, summary } = checkOscMap(inputs);
  if (errors.length) {
    console.error(`check-osc-map: ${errors.length} problem(s)`);
    for (const e of errors) console.error(`  ${e}`);
    process.exit(1);
  }
  for (const line of summary) console.log(line);
}

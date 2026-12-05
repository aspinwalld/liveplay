// The machine's own settings, editable from the settings page (P3a).
//
// S3 gave liveplay.json a reader and said out loud that the server would never
// write it. P3 gives it a writer, which is only not a contradiction because of
// how the writer behaves: it touches ONLY the keys a request names, so the file
// stays sparse and an installation keeps taking improved defaults for
// everything nobody has chosen. Most of this suite is about that, and about the
// page not being able to lie.
//
// What this pins:
//   • SPARSE STAYS SPARSE. Patching one key writes one key. A file with two
//     keys in it does not become a file with thirteen.
//   • Null CLEARS a key, which is how "stop pinning this, go back to the
//     built-in default" is said. Without it a value could be changed but never
//     un-chosen, and the sparse file would fill up one edit at a time.
//   • THE PAGE CANNOT LIE ABOUT PROVENANCE. A value supplied by a flag or the
//     environment reports `source` and `overridden`, because the desktop app
//     always launches with --port: a port field that accepted an edit and said
//     nothing would write the file, report success, and change nothing.
//   • ...and it still writes. Being overridden does not make the file
//     read-only — the stored value is what applies once the flag goes away —
//     so the response says which keys were written but are not in force, and
//     distinguishes "waiting for a restart" from "shadowed by a flag", which
//     are different facts with different fixes.
//   • THE LOCK IS A LOCK (R3). --lock-server-config refuses every write with
//     403, including from an administrator, and cannot be turned off through
//     the API — a lock an admin can pick over the network is not one.
//   • Validation drops key by key rather than failing the patch, matching the
//     project settings registry, and out-of-range values cannot get in by the
//     API door that the file door would have refused.
//   • It is ADMIN-ONLY. An operator is refused; this is the Server tier, and
//     fsRoots in particular decides how much of the filesystem the API can
//     reach.
//   • THE OSC OBJECT (OSC WP4) keeps the same rules one level down: merged
//     member by member, sparse, a bad member dropped and NAMED by its path, a
//     list refused whole, the lock honoured. It is listed under `objects`, not
//     `fields`, so a Server pane that renders every field as one input (every
//     desktop up to 2.6) never sees it. And it applies LIVE: a PATCH reaches
//     the plugin at once, and GET /api/osc/status (admin) reports it.
//
// The OSC half runs against either build. A release build runs the OSC
// plugin itself (OSC WP5): it checks the plugin listens, and where, as each
// change lands, and pings it over UDP to see a new lease in force. A build
// with -DLIVEPLAY_TEST_SERVICE_PLUGIN=ON runs the test plugin as "osc"
// (LIVEPLAY_TEST_SERVICE_ID, set below; the real one is then left out), and
// checks what the plugin was handed at start and on every change. Which one
// answered is read from the shape of its status.
//
// Starts its own servers (it is testing boot-time provenance and a lock), on
// 127.0.0.1, so the OSC plugin listens on this computer only. It OWNS
// liveplay.json and users.json beside the binary for the duration — both are
// moved aside and put back.
//
//   node server/tests/e2e/server-config-e2e.js [path-to-liveplay-server]
const { spawn } = require('child_process');
const dgram = require('dgram');
const path = require('path');
const fs   = require('fs');
const osc  = require('./lib/osc');

const EXE = process.argv[2] || path.join('server', 'build', 'Release',
  process.platform === 'win32' ? 'liveplay-server.exe' : 'liveplay-server');

const PORT       = 4575;
const OSC_PORT   = 4590;   // what section 4b turns OSC on at
const EXE_DIR    = path.dirname(path.resolve(EXE));
const CONFIG     = path.join(EXE_DIR, 'liveplay.json');
const USERS_JSON = path.join(EXE_DIR, 'users.json');
const PREFS_DIR  = path.join(EXE_DIR, 'prefs');
const C_BACKUP   = CONFIG     + '.e2e-backup';
const U_BACKUP   = USERS_JSON + '.e2e-backup';
const P_BACKUP   = PREFS_DIR  + '.e2e-backup';

const ADMIN_NAME = 'e2e-cfg-admin';
const ADMIN_PASS = 'correct-horse-battery';
const OP_NAME    = 'e2e-cfg-operator';
const OP_PASS    = 'stapler-in-the-jelly';

let failures = 0;
const ok = (n, p, d) => {
  if (d === undefined) d = '(no detail given — fix the assertion)';
  console.log(`${p ? 'PASS' : 'FAIL'}  ${n}   ${d}`);
  if (!p) failures++;
};
const sleep = ms => new Promise(r => setTimeout(r, ms));

async function req(p, { method = 'GET', token, body } = {}) {
  const headers = {};
  if (token) headers.Authorization = `Bearer ${token}`;
  if (body !== undefined) headers['Content-Type'] = 'application/json';
  try {
    const r = await fetch(`http://127.0.0.1:${PORT}${p}`, {
      method, headers,
      body: body === undefined ? undefined : JSON.stringify(body),
    });
    const t = await r.text();
    let parsed; try { parsed = JSON.parse(t); } catch { parsed = t; }
    return { status: r.status, body: parsed };
  } catch (e) {
    return { status: 0, body: null, unreachable: String(e.cause || e) };
  }
}

async function waitForHealth(tries = 40) {
  for (let i = 0; i < tries; i++) {
    try { const r = await fetch(`http://127.0.0.1:${PORT}/api/health`); if (r.ok) return true; }
    catch { /* not up yet */ }
    await sleep(250);
  }
  return false;
}

const login = async (name, password) => {
  const r = await req('/api/auth/login', { method: 'POST', body: { name, password } });
  return (r.body && r.body.token) || '';
};

const readConfig = () => {
  try { return JSON.parse(fs.readFileSync(CONFIG, 'utf8')); } catch { return null; }
};
const fieldOf = (body, key) =>
  (body && Array.isArray(body.fields) ? body.fields.find(f => f.key === key) : null) || {};
const objectOf = (body, key) =>
  (body && Array.isArray(body.objects) ? body.objects.find(f => f.key === key) : null) || {};
// Equal as JSON, whatever order an object's keys come in (the server writes
// them sorted).
const sorted = v => Array.isArray(v) ? v.map(sorted)
  : v && typeof v === 'object' ? Object.fromEntries(Object.keys(v).sort().map(k => [k, sorted(v[k])]))
  : v;
const same = (a, b) => JSON.stringify(sorted(a)) === JSON.stringify(sorted(b));
const droppedHas = (body, prefix, part = '') =>
  Array.isArray(body && body.dropped) &&
  body.dropped.some(d => d.startsWith(prefix + ' (') && d.includes(part));

// One /liveplay/ping over UDP to the OSC plugin; true once the pong is back.
const udpPing = () => new Promise((resolve) => {
  const sock = dgram.createSocket('udp4');
  const done = (v) => { clearTimeout(timer); try { sock.close(); } catch { /* closed */ } resolve(v); };
  const timer = setTimeout(() => done(false), 2000);
  sock.on('message', (buf) => {
    try { done(osc.decode(buf).address === '/liveplay/pong'); } catch { done(false); }
  });
  sock.on('error', () => done(false));
  sock.send(osc.message('/liveplay/ping', [{ type: 'i', value: 1 }]), OSC_PORT, '127.0.0.1');
});
// The real plugin's status: is it listening, over both transports, there?
const listensAt = (status, address) =>
  !!status && status.udp?.listening === true && status.tcp?.listening === true &&
  status.udp?.address === address && status.tcp?.address === address;

(async () => {
  let proc = null;
  // The test plugin, in a build that has it, plays the OSC plugin; a release
  // build ignores both variables.
  // What the server printed since it was last started, colours removed: the
  // boot-time warnings about liveplay.json go to the console.
  let consoleText = '';
  const startServer = (extraArgs = [], env = {}) => {
    consoleText = '';
    proc = spawn(EXE, ['--port', String(PORT), '--bind', '127.0.0.1', ...extraArgs], {
      stdio: ['ignore', 'pipe', 'pipe'],
      env: { ...process.env, LIVEPLAY_TEST_SERVICE: '', LIVEPLAY_TEST_SERVICE_DIR: '',
             LIVEPLAY_TEST_SERVICE_ID: 'osc', ...env },
    });
    const take = d => { consoleText += String(d).replace(/\x1b\[[0-9;]*m/g, ''); };
    proc.stdout.on('data', take);
    proc.stderr.on('data', take);
    return proc;
  };
  const oscStatus = async (token) => (await req('/api/osc/status', { token })).body || {};
  // Decided in section 1 from the status's shape: the test plugin reports the
  // config it was handed (`config`, `applied`), the real one its sockets.
  let hasPlugin = false;   // the test plugin stands in for OSC
  let realOsc = false;     // the OSC plugin itself
  const stopServer = async () => {
    if (!proc) return;
    try { proc.kill(); } catch { /* already gone */ }
    proc = null;
    await sleep(1200);
  };

  let hadCfg = false, hadUsers = false, hadPrefs = false;
  try {
    if (fs.existsSync(CONFIG))     { fs.renameSync(CONFIG, C_BACKUP);     hadCfg = true; }
    if (fs.existsSync(USERS_JSON)) { fs.renameSync(USERS_JSON, U_BACKUP); hadUsers = true; }
    if (fs.existsSync(PREFS_DIR))  { fs.renameSync(PREFS_DIR, P_BACKUP);  hadPrefs = true; }
  } catch (e) {
    console.log(`FAIL  could not move existing state aside   ${e}`);
    process.exit(1);
  }

  let adminToken = '', opToken = '';

  try {
    // =====================================================================
    // 1. No accounts yet — the route is reachable, because nobody is an admin
    // =====================================================================
    startServer();
    ok('the server starts with no config file', await waitForHealth(), `port ${PORT}`);
    ok('...and wrote no liveplay.json just by starting',
       !fs.existsSync(CONFIG), CONFIG);

    let r = await req('/api/server/config');
    ok('GET /api/server/config describes every key in the schema',
       r.status === 200 && Array.isArray(r.body.fields) && r.body.fields.length >= 13,
       `${r.status}, ${r.body && r.body.fields && r.body.fields.length} field(s)`);
    ok('...and reports the file it would write, so the page can name it',
       typeof r.body.path === 'string' && r.body.path.endsWith('liveplay.json'),
       String(r.body && r.body.path));
    ok('...and that nothing is locked by default, matching every other posture knob',
       r.body.locked === false, `locked=${r.body && r.body.locked}`);

    // The desktop app always launches with --port, and so does this suite.
    // This is the assertion that keeps the settings page honest.
    ok('a value supplied by a command-line flag says so',
       fieldOf(r.body, 'port').source === 'cli',
       `port source=${fieldOf(r.body, 'port').source}`);
    ok('...and is marked as overridden, so the page greys it rather than lying',
       fieldOf(r.body, 'port').overridden === true,
       `overridden=${fieldOf(r.body, 'port').overridden}`);
    ok('a value nobody set reports the built-in default as its source',
       fieldOf(r.body, 'corsOrigin').source === 'default' &&
       fieldOf(r.body, 'corsOrigin').overridden === false,
       `corsOrigin source=${fieldOf(r.body, 'corsOrigin').source}`);
    ok('...and still reports what is in force, so the form is never blank',
       fieldOf(r.body, 'corsOrigin').value === '*',
       `corsOrigin value=${JSON.stringify(fieldOf(r.body, 'corsOrigin').value)}`);
    ok('the two policy keys are marked as such — the lock exists for them',
       fieldOf(r.body, 'fsRoots').policy === true &&
       fieldOf(r.body, 'corsOrigin').policy === true &&
       fieldOf(r.body, 'meterHz').policy === false,
       `fsRoots=${fieldOf(r.body, 'fsRoots').policy} meterHz=${fieldOf(r.body, 'meterHz').policy}`);
    ok('every field says when a change takes effect',
       r.body.fields.every(f => f.appliesAt === 'restart' || f.appliesAt === 'live'),
       `distinct: ${[...new Set(r.body.fields.map(f => f.appliesAt))].join(',')}`);
    ok('numeric fields carry their range, so the page validates the same way the server does',
       fieldOf(r.body, 'meterHz').min === 1 && fieldOf(r.body, 'meterHz').max === 120,
       `meterHz ${fieldOf(r.body, 'meterHz').min}..${fieldOf(r.body, 'meterHz').max}`);

    // The OSC object. Not in `fields`: every Server pane up to 2.6 draws each
    // entry there as one input, and an object would be a box that can't hold it.
    let osc = objectOf(r.body, 'osc');
    ok('osc is listed under objects, not fields, so an older Server pane never draws it',
       !r.body.fields.some(f => f.key === 'osc') && osc.type === 'object',
       `fields: ${r.body.fields.map(f => f.key).join(',')}; objects: ` +
       `${(r.body.objects || []).map(f => f.key).join(',')}`);
    ok('...applies live, and with nothing stored reports the defaults as its source',
       osc.appliesAt === 'live' && osc.source === 'default' && osc.stored === null &&
       osc.overridden === false, `${osc.appliesAt} ${osc.source} stored=${JSON.stringify(osc.stored)}`);
    ok('...and the value in force is every member at its default',
       osc.value && osc.value.enabled === false && osc.value.port === 4482 && osc.value.bind === '' &&
       same(osc.value.allow, []) && same(osc.value.destinations, []) && osc.value.leaseSeconds === 30,
       JSON.stringify(osc.value));
    const portMember = (osc.members || []).find(m => m.key === 'port') || {};
    const allowMember = (osc.members || []).find(m => m.key === 'allow') || {};
    ok('its members carry their ranges and defaults, so the OSC pane validates as the server does',
       portMember.min === 1 && portMember.max === 65535 && portMember.default === 4482 &&
       allowMember.type === 'list' && (allowMember.members || []).some(m => m.key === 'cidr' && m.required),
       JSON.stringify(portMember));

    let st = await req('/api/osc/status');
    ok('GET /api/osc/status answers', st.status === 200, `${st.status} ${JSON.stringify(st.body)}`);
    hasPlugin = !!st.body?.status && 'applied' in st.body.status;
    realOsc   = !!st.body?.status && 'udp' in st.body.status;
    ok(`...naming the plugin's state (${hasPlugin ? 'the test plugin plays osc' : realOsc ? 'the OSC plugin' : 'neither?'})`,
       st.body && st.body.state === 'running' && st.body.enabled === false && (hasPlugin || realOsc),
       JSON.stringify(st.body));
    if (hasPlugin) {
      const c = st.body.status && st.body.status.config;
      ok('the plugin started with the defaults, its bind made the server\'s own address',
         c && c.enabled === false && c.port === 4482 && c.bind === '127.0.0.1' &&
         st.body.status?.applied === 0, JSON.stringify(st.body.status));
    } else if (realOsc) {
      const s = st.body.status;
      ok('the OSC plugin is off: it listens on nothing and has no clients',
         s.udp?.listening === false && s.tcp?.listening === false && s.udp?.address === null &&
         s.tcp?.address === null && Array.isArray(s.clients) && s.clients.length === 0, JSON.stringify(s));
    }

    // =====================================================================
    // 2. Sparse stays sparse
    // =====================================================================
    r = await req('/api/server/config', {
      method: 'PATCH', body: { corsOrigin: 'https://console.example' },
    });
    ok('a patch of one key succeeds', r.status === 200, `${r.status}`);
    let file = readConfig();
    ok('...and writes exactly that key, not the whole configuration',
       file && Object.keys(file).filter(k => k !== 'schema_version').length === 1 &&
       file.corsOrigin === 'https://console.example',
       JSON.stringify(file));
    ok('...stamped with the schema version, so an older server knows what it is reading',
       file && file.schema_version === 1, `schema_version=${file && file.schema_version}`);

    r = await req('/api/server/config', { method: 'PATCH', body: { meterHz: 15 } });
    file = readConfig();
    ok('a second patch adds its key and leaves the first alone',
       file && file.meterHz === 15 && file.corsOrigin === 'https://console.example',
       JSON.stringify(file));

    // The one that matters for sparseness: without this, a value could be
    // changed but never un-chosen, and the file would fill up one edit at a
    // time until every default was frozen.
    r = await req('/api/server/config', { method: 'PATCH', body: { meterHz: null } });
    file = readConfig();
    ok('a null CLEARS a key rather than storing null',
       r.status === 200 && file && !('meterHz' in file),
       JSON.stringify(file));

    // =====================================================================
    // 3. Validation — dropped key by key, same rules as the file door
    // =====================================================================
    r = await req('/api/server/config', {
      method: 'PATCH',
      body: {
        meterHz: 9999,            // out of range
        port: 'not-a-number',     // wrong type
        corsOrigin: '',           // empty means unset, and unset is null
        notASetting: 'whatever',  // unknown
        maxUploadMb: 64,          // ...and one good one
      },
    });
    ok('a patch of mostly-invalid values still returns 200 rather than failing the form',
       r.status === 200, `${r.status}`);
    ok('...and says what it dropped, so the page can show it against the right fields',
       Array.isArray(r.body.dropped) && r.body.dropped.length === 4,
       JSON.stringify(r.body && r.body.dropped));
    file = readConfig();
    ok('...none of the bad values were stored',
       file && file.meterHz === undefined && file.port === undefined &&
       file.notASetting === undefined,
       JSON.stringify(file));
    ok('...the earlier corsOrigin survived an empty-string patch rather than being cleared',
       file && file.corsOrigin === 'https://console.example',
       `corsOrigin=${file && file.corsOrigin}`);
    ok('...and the one good key in the same patch landed',
       file && file.maxUploadMb === 64, `maxUploadMb=${file && file.maxUploadMb}`);

    // =====================================================================
    // 4. Written, but not in force — and the two reasons are different
    // =====================================================================
    r = await req('/api/server/config', {
      method: 'PATCH', body: { port: 4999, maxUploadMb: 32 },
    });
    ok('a key the command line is supplying is still WRITTEN — the file is what applies later',
       r.status === 200 && readConfig().port === 4999,
       `stored port=${readConfig().port}`);
    ok('...but is reported as overridden at launch, not as pending a restart',
       Array.isArray(r.body.overriddenAtLaunch) &&
       r.body.overriddenAtLaunch.includes('port') &&
       !(r.body.restartRequired || []).includes('port'),
       `overridden=${JSON.stringify(r.body.overriddenAtLaunch)} ` +
       `restart=${JSON.stringify(r.body.restartRequired)}`);
    ok('...while a key nobody is overriding is reported as pending a restart',
       (r.body.restartRequired || []).includes('maxUploadMb'),
       `restart=${JSON.stringify(r.body.restartRequired)}`);

    // =====================================================================
    // 4b. The OSC object (WP4): merged, dropped by member, applied live
    // =====================================================================
    r = await req('/api/server/config', {
      method: 'PATCH',
      body: { osc: {
        enabled: true, port: 4590,
        allow: [{ cidr: '127.0.0.1', role: 'control' }],
        destinations: [{ name: 'FOH iPad', host: '127.0.0.1', port: 9000 }],
      } },
    });
    file = readConfig();
    ok('an osc patch succeeds', r.status === 200 && same(r.body.dropped, []),
       `${r.status} dropped=${JSON.stringify(r.body && r.body.dropped)}`);
    ok('...stores only the members named, the CIDR as a network, the destination unpadded',
       file && same(file.osc, {
         enabled: true, port: 4590,
         allow: [{ cidr: '127.0.0.1/32', role: 'control' }],
         destinations: [{ name: 'FOH iPad', host: '127.0.0.1', port: 9000 }],
       }), JSON.stringify(file && file.osc));
    ok('...and is neither pending a restart nor overridden',
       !(r.body.restartRequired || []).includes('osc') && !(r.body.overriddenAtLaunch || []).includes('osc'),
       `restart=${JSON.stringify(r.body.restartRequired)} overridden=${JSON.stringify(r.body.overriddenAtLaunch)}`);
    st = await oscStatus();
    if (hasPlugin || realOsc) {
      ok('it was applied live: the response says so', same(r.body.appliedLive, ['osc']) &&
         same(r.body.notAppliedLive, {}), `${JSON.stringify(r.body.appliedLive)} ${JSON.stringify(r.body.notAppliedLive)}`);
    }
    if (hasPlugin) {
      const c = st.status && st.status.config;
      ok('...and the plugin has it, without a restart',
         st.status && st.status?.applied === 1 && c && c.enabled === true && c.port === 4590,
         JSON.stringify(st.status));
      ok('...over the defaults, its bind the server\'s own, its destination filled in',
         c && c.bind === '127.0.0.1' && c.udp === true && c.leaseSeconds === 30 &&
         same(c.allow, [{ cidr: '127.0.0.1/32', role: 'control' }]) &&
         same(c.destinations, [{ name: 'FOH iPad', host: '127.0.0.1', port: 9000, enabled: true,
                                 patterns: ['//'], timeHz: 4, meterHz: 10, booleans: 'int', bundles: false }]),
         JSON.stringify(c));
    } else if (realOsc) {
      ok('...and the OSC plugin listens on it, without a restart, at the server\'s own address',
         listensAt(st.status, `127.0.0.1:${OSC_PORT}`), JSON.stringify(st.status));
      ok('...and answers a ping from an address the allow-list admits', await udpPing(),
         `udp 127.0.0.1:${OSC_PORT}`);
    }
    ok('the status reports the setting in force', st.enabled === true, JSON.stringify(st));
    r = await req('/api/server/config');
    osc = objectOf(r.body, 'osc');
    ok('GET reports it from the file now (live), stored apart from what is in force',
       osc.source === 'file' && same(osc.stored, file.osc) && osc.value.port === 4590 &&
       osc.value.udp === true, `source=${osc.source} value=${JSON.stringify(osc.value)}`);

    // A bad member is refused BY NAME; the good one beside it lands.
    r = await req('/api/server/config', { method: 'PATCH', body: { osc: { port: 0, leaseSeconds: 10 } } });
    file = readConfig();
    ok('a bad member is dropped and named with its path and range',
       r.status === 200 && droppedHas(r.body, 'osc.port', '= 0 is outside the supported range [1, 65535]'),
       JSON.stringify(r.body && r.body.dropped));
    ok('...the stored port survives, and the good member beside it landed (merged, not replaced)',
       file.osc.port === 4590 && file.osc.leaseSeconds === 10 && file.osc.enabled === true,
       JSON.stringify(file.osc));
    if (hasPlugin) {
      st = await oscStatus();
      ok('...and the plugin was handed the result', st.status?.applied === 2 &&
         st.status?.config?.port === 4590 && st.status?.config?.leaseSeconds === 10, JSON.stringify(st.status));
    } else if (realOsc) {
      // The lease is the one change a client can see: a fresh ping starts one.
      const pinged = await udpPing();
      st = await oscStatus();
      const left = (st.status?.clients || []).map(c => c.leaseLeftMs);
      ok('...and the plugin has it: a client\'s lease is now 10 s, not 30',
         pinged && left.length > 0 && left.every(ms => ms > 0 && ms <= 10000) &&
         listensAt(st.status, `127.0.0.1:${OSC_PORT}`), `pong=${pinged} leaseLeftMs=${JSON.stringify(left)}`);
    }

    // A list is replaced whole, so it is refused whole, naming the entry.
    r = await req('/api/server/config', {
      method: 'PATCH',
      body: { osc: { allow: [{ cidr: '127.0.0.1', role: 'control' }, { cidr: '192.168.1.5/24', role: 'read' }] } },
    });
    file = readConfig();
    ok('an allow-list with one bad entry is refused, naming the entry and the network meant',
       droppedHas(r.body, 'osc.allow[1].cidr', '192.168.1.0/24'), JSON.stringify(r.body && r.body.dropped));
    ok('...and the stored list is untouched, not cut down to the good entries',
       same(file.osc.allow, [{ cidr: '127.0.0.1/32', role: 'control' }]), JSON.stringify(file.osc.allow));
    r = await req('/api/server/config', {
      method: 'PATCH',
      body: { osc: { destinations: [{ name: 'FOH iPad', host: '127.0.0.1', port: 9000 },
                                    { name: 'foh ipad', host: '127.0.0.2', port: 9001 }] } },
    });
    ok('two destinations may not share a name, case aside',
       droppedHas(r.body, 'osc.destinations[1].name', 'already used by osc.destinations[0]') &&
       readConfig().osc.destinations.length === 1, JSON.stringify(r.body && r.body.dropped));
    r = await req('/api/server/config', { method: 'PATCH', body: { osc: { notAThing: 1 } } });
    ok('an unknown member is named', droppedHas(r.body, 'osc.notAThing', 'not a known setting'),
       JSON.stringify(r.body && r.body.dropped));
    const appliedBefore = hasPlugin ? (await oscStatus()).status?.applied : 0;
    r = await req('/api/server/config', { method: 'PATCH', body: { osc: 'on' } });
    ok('osc that is not an object is dropped, and nothing is handed on',
       droppedHas(r.body, 'osc', 'must be an object') && same(r.body.appliedLive, []) &&
       same(r.body.notAppliedLive, {}) &&
       (!hasPlugin || (await oscStatus()).status?.applied === appliedBefore),
       `${JSON.stringify(r.body && r.body.dropped)} applied=${JSON.stringify(r.body && r.body.appliedLive)}`);

    // Null puts one member back to its default, without touching the rest.
    r = await req('/api/server/config', { method: 'PATCH', body: { osc: { leaseSeconds: null } } });
    file = readConfig();
    ok('a null member goes back to its default, unstored',
       !('leaseSeconds' in file.osc) && file.osc.port === 4590, JSON.stringify(file.osc));
    if (hasPlugin) {
      st = await oscStatus();
      ok('...and the plugin is handed the default', st.status?.config?.leaseSeconds === 30,
         JSON.stringify(st.status?.config ?? null));
    } else if (realOsc) {
      const pinged = await udpPing();
      st = await oscStatus();
      const left = (st.status?.clients || []).map(c => c.leaseLeftMs);
      ok('...and the plugin is handed the default: a fresh lease is 30 s again',
         pinged && left.length > 0 && left.every(ms => ms > 10000 && ms <= 30000),
         `pong=${pinged} leaseLeftMs=${JSON.stringify(left)}`);
    }

    // =====================================================================
    // 5. It survives a restart, and provenance flips to the file
    // =====================================================================
    await req('/api/server/config', { method: 'PATCH', body: { port: null } });
    await stopServer();
    // A hand edit the API would have refused: the server must still boot, and
    // that one member must give way to its default.
    {
      const f = readConfig();
      f.osc.maxClients = 0;
      fs.writeFileSync(CONFIG, JSON.stringify(f, null, 2));
    }
    startServer();
    ok('the server restarts, reading what was written', await waitForHealth(), `port ${PORT}`);
    r = await req('/api/server/config');
    osc = objectOf(r.body, 'osc');
    ok('a bad member in a hand-edited file is shown as stored, and its default is in force',
       osc.stored && osc.stored.maxClients === 0 && osc.value.maxClients === 32 && osc.value.port === 4590,
       `stored=${JSON.stringify(osc.stored)} value=${JSON.stringify(osc.value)}`);
    {
      const line = consoleText.split('\n').find(l => l.includes(
        "liveplay.json: osc.maxClients (= 0 is outside the supported range [1, 256]) - ignoring"));
      ok('...and the boot warning names it by its path and range, as the settings page would',
         !!line, line ? line.trim().slice(0, 160) : '(no such line on the console)');
      ok("...without calling osc itself an unknown key", !/unknown key 'osc'/.test(consoleText));
    }
    if (hasPlugin) {
      st = await oscStatus();
      ok('the plugin started with what was stored, the bad member at its default',
         st.state === 'running' && st.status?.applied === 0 && st.status?.config?.port === 4590 &&
         st.status?.config?.enabled === true && st.status?.config?.maxClients === 32,
         JSON.stringify(st.status));
    } else if (realOsc) {
      st = await oscStatus();
      ok('the OSC plugin started with what was stored: on, listening where it was',
         st.state === 'running' && listensAt(st.status, `127.0.0.1:${OSC_PORT}`) && await udpPing(),
         JSON.stringify(st.status));
    }

    r = await req('/api/server/config');
    ok('a value written through the API is in force after a restart',
       fieldOf(r.body, 'corsOrigin').value === 'https://console.example',
       `corsOrigin=${JSON.stringify(fieldOf(r.body, 'corsOrigin').value)}`);
    ok('...and now reports the FILE as its source, not a flag or a default',
       fieldOf(r.body, 'corsOrigin').source === 'file' &&
       fieldOf(r.body, 'corsOrigin').overridden === false,
       `source=${fieldOf(r.body, 'corsOrigin').source}`);
    ok('...and the page can show what is stored separately from what is in force',
       fieldOf(r.body, 'corsOrigin').stored === 'https://console.example',
       `stored=${JSON.stringify(fieldOf(r.body, 'corsOrigin').stored)}`);

    // =====================================================================
    // 6. The environment tier still reports itself
    // =====================================================================
    await stopServer();
    // ...and, in a build with the test plugin, one that refuses every change.
    startServer([], { LIVEPLAY_CORS_ORIGIN: 'https://env.example', LIVEPLAY_TEST_SERVICE: 'throw-apply' });
    ok('the server restarts with an environment override', await waitForHealth(), `port ${PORT}`);
    r = await req('/api/server/config', { method: 'PATCH', body: { osc: { maxClients: 16 } } });
    ok('a setting the plugin can\'t take is still stored, for its next start',
       r.status === 200 && readConfig().osc.maxClients === 16, JSON.stringify(readConfig().osc));
    if (hasPlugin) {
      st = await oscStatus();
      ok('...and the response says it was not applied, and why',
         same(r.body.appliedLive, []) &&
         /refused its settings on purpose/.test((r.body.notAppliedLive || {}).osc || ''),
         `${JSON.stringify(r.body.appliedLive)} ${JSON.stringify(r.body.notAppliedLive)}`);
      ok('...while the plugin keeps running on what it had',
         st.state === 'running' && st.status?.config?.maxClients === 32, JSON.stringify(st));
    } else if (realOsc) {
      // The OSC plugin refuses nothing valid: the stand-in's failure is not its to play.
      st = await oscStatus();
      ok('...and the OSC plugin takes it live, still listening',
         same(r.body.appliedLive, ['osc']) && listensAt(st.status, `127.0.0.1:${OSC_PORT}`),
         `${JSON.stringify(r.body.appliedLive)} ${JSON.stringify(st.status)}`);
    }
    r = await req('/api/server/config');
    ok('an environment variable beats the file, and says so',
       fieldOf(r.body, 'corsOrigin').source === 'env' &&
       fieldOf(r.body, 'corsOrigin').value === 'https://env.example',
       `source=${fieldOf(r.body, 'corsOrigin').source} ` +
       `value=${JSON.stringify(fieldOf(r.body, 'corsOrigin').value)}`);
    ok('...while still showing the file value underneath it, so the page can explain the conflict',
       fieldOf(r.body, 'corsOrigin').stored === 'https://console.example',
       `stored=${JSON.stringify(fieldOf(r.body, 'corsOrigin').stored)}`);

    // =====================================================================
    // 7. The lock (R3)
    // =====================================================================
    await stopServer();
    startServer(['--lock-server-config']);
    ok('the server restarts with the configuration locked', await waitForHealth(), `port ${PORT}`);

    r = await req('/api/server/config');
    ok('the lock is reported, so the page renders read-only instead of failing on save',
       r.body && r.body.locked === true, `locked=${r.body && r.body.locked}`);

    const beforeLock = JSON.stringify(readConfig());
    r = await req('/api/server/config', { method: 'PATCH', body: { meterHz: 42 } });
    ok('a write is refused with 403 while locked',
       r.status === 403, `${r.status} ${JSON.stringify(r.body)}`);
    ok('...and the file is untouched',
       JSON.stringify(readConfig()) === beforeLock,
       `before ${beforeLock} / after ${JSON.stringify(readConfig())}`);

    // The whole point: a lock that can be turned off through the thing it
    // locks is not a lock.
    r = await req('/api/server/config', {
      method: 'PATCH', body: { lockServerConfig: false },
    });
    ok('the lock cannot be turned off through the API it locks',
       r.status === 403, `${r.status}`);

    // The live setting is locked too: nothing written, nothing handed on.
    r = await req('/api/server/config', { method: 'PATCH', body: { osc: { enabled: false } } });
    ok('an osc write is refused with 403 while locked, and the file is untouched',
       r.status === 403 && JSON.stringify(readConfig()) === beforeLock, `${r.status}`);
    if (hasPlugin) {
      st = await oscStatus();
      ok('...and the plugin was handed nothing', st.status?.applied === 0 &&
         st.status?.config?.enabled === true, JSON.stringify(st.status));
    } else if (realOsc) {
      st = await oscStatus();
      ok('...and the OSC plugin was not turned off', listensAt(st.status, `127.0.0.1:${OSC_PORT}`),
         JSON.stringify(st.status));
    }
    r = await req('/api/server/config');
    ok('the OSC settings still read while locked, so the pane can show them read-only',
       r.status === 200 && objectOf(r.body, 'osc').value.enabled === true,
       JSON.stringify(objectOf(r.body, 'osc').value));

    // =====================================================================
    // 8. Server tier — administrators only
    // =====================================================================
    await stopServer();
    startServer();
    ok('the server restarts unlocked', await waitForHealth(), `port ${PORT}`);

    r = await req('/api/users', {
      method: 'POST', body: { name: ADMIN_NAME, password: ADMIN_PASS, role: 'admin' },
    });
    ok('an administrator account can be created', r.status === 200, `${r.status}`);
    adminToken = await login(ADMIN_NAME, ADMIN_PASS);
    await req('/api/users', {
      method: 'POST', token: adminToken,
      body: { name: OP_NAME, password: OP_PASS, role: 'operator' },
    });
    opToken = await login(OP_NAME, OP_PASS);
    ok('...and an operator account', opToken.length > 0,
       `operator token ${opToken ? 'issued' : 'MISSING'}`);

    r = await req('/api/server/config');
    ok('with accounts configured, reading the config needs a token at all',
       r.status === 401, `${r.status}`);

    r = await req('/api/server/config', { token: opToken });
    ok('an operator is refused the machine\'s configuration',
       r.status === 403, `${r.status}`);
    r = await req('/api/server/config', {
      method: 'PATCH', token: opToken, body: { corsOrigin: 'https://operator.example' },
    });
    ok('...and cannot widen the filesystem or CORS policy by writing it',
       r.status === 403 && readConfig().corsOrigin !== 'https://operator.example',
       `${r.status}, stored=${readConfig().corsOrigin}`);

    r = await req('/api/server/config', { token: adminToken });
    ok('an administrator can read it', r.status === 200, `${r.status}`);
    r = await req('/api/server/config', {
      method: 'PATCH', token: adminToken, body: { meterHz: 25 },
    });
    ok('...and write it', r.status === 200 && readConfig().meterHz === 25,
       `${r.status}, meterHz=${readConfig().meterHz}`);

    // The OSC status: which devices are connected and from where. The
    // venue's business, like the client list.
    r = await req('/api/osc/status');
    ok('the OSC status needs a token once accounts exist', r.status === 401, `${r.status}`);
    r = await req('/api/osc/status', { token: opToken });
    ok('...and an operator is refused it', r.status === 403, `${r.status}`);
    r = await req('/api/osc/status', { token: adminToken });
    ok('...while an administrator reads it', r.status === 200 && typeof r.body.state === 'string',
       `${r.status} ${JSON.stringify(r.body)}`);
    r = await req('/api/tokens', {
      method: 'POST', token: adminToken, body: { name: 'e2e-cfg-token', password: ADMIN_PASS },
    });
    const apiToken = (r.body && r.body.token) || '';
    ok('an API token can be issued', apiToken.startsWith('lpk1_'), `${r.status}`);
    r = await req('/api/osc/status', { token: apiToken });
    ok('...and is refused the OSC status (never an administrator)', r.status === 403, `${r.status}`);
    r = await req('/api/server/config', { method: 'PATCH', token: apiToken, body: { osc: { enabled: false } } });
    ok('...and the OSC settings', r.status === 403 && readConfig().osc.enabled === true, `${r.status}`);

  } catch (e) {
    ok('the suite ran to completion', false, String(e && e.stack || e));
  } finally {
    await stopServer();
    try { fs.rmSync(CONFIG, { force: true }); } catch { /* ignore */ }
    try { fs.rmSync(USERS_JSON, { force: true }); } catch { /* ignore */ }
    try { fs.rmSync(PREFS_DIR, { recursive: true, force: true }); } catch { /* ignore */ }
    try { if (hadCfg)   fs.renameSync(C_BACKUP, CONFIG); } catch { /* ignore */ }
    try { if (hadUsers) fs.renameSync(U_BACKUP, USERS_JSON); } catch { /* ignore */ }
    try { if (hadPrefs) fs.renameSync(P_BACKUP, PREFS_DIR); } catch { /* ignore */ }
  }

  console.log(failures === 0
    ? '\nAll server-configuration assertions passed.'
    : `\n${failures} assertion(s) FAILED.`);
  process.exit(failures === 0 ? 0 : 1);
})();

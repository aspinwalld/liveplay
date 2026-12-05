// Exercise the shipped send handler and inspect window-independent Settings placement.
// Usage: node client/tests/mixer-regression-tests.js
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const ts = require('typescript');
const { parse } = require('@vue/compiler-sfc');
const { baseParse } = require('@vue/compiler-dom');
const read = name => fs.readFileSync(path.join(__dirname, '..', 'app', name), 'utf8');

(async () => {
  const source = parse(read('components/BusSendList.vue')).descriptor.scriptSetup.content;
  const calls = [];
  let rejectPatch = false;
  const server = {
    async patchBus(id, patch) {
      calls.push(['patch', id, patch]);
      if (rejectPatch) throw new Error('409 — {"error":"refused"}');
    },
    async fetchBuses() { calls.push(['refresh']); },
  };
  const context = vm.createContext({
    defineProps: () => ({ bus: { id: 'source', sends: [] }, buses: [] }),
    useLocalization: () => ({ t: key => key }),
    useLiveplayServer: () => server,
    useProject: () => ({ saveProject: () => { calls.push(['save']); return Promise.resolve(true); } }),
    computed: fn => ({ get value() { return fn(); } }),
    ref: value => ({ value }), onBeforeUnmount: () => {},
    setTimeout: () => 1, clearTimeout: () => {},
    exports: {},
  });
  vm.runInContext(ts.transpileModule(source, {
    compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022 },
  }).outputText, context);
  const next = [{ id: 'destination', tap: 'pre', levelDb: -6 }];
  await context.commit(next);
  assert.deepEqual(JSON.parse(JSON.stringify(calls)), [['patch', 'source', { sends: next }], ['save']]);
  calls.length = 0;
  rejectPatch = true;
  await context.commit(next);
  assert.deepEqual(calls.map(c => c[0]), ['patch', 'refresh']);

  const template = parse(read('app.vue')).descriptor.template.content;
  const root = baseParse(template).children.find(node => node.tag === 'div');
  const settings = root.children.filter(node => node.tag === 'SettingsPage');
  assert.equal(settings.length, 1, 'Settings must render outside the window-mode branches');
  assert.equal(settings[0].props.length, 0, 'Settings placement must be unconditional');
  console.log('PASS: successful send edits save, refused edits do not; Settings is available in every window.');

  // Renumbering a strip (OSC D-26), through MixerStrip.vue's shipped script:
  // a free number is patched and saved; a refused one saves nothing and puts
  // the server's reason — which names the bus that has the number — on the
  // strip; the same number, an empty field, or a role holder with no number
  // sends nothing. The script runs with its imports stubbed; one line is
  // appended to reach the refs it keeps in script scope.
  const strip = parse(read('components/MixerStrip.vue')).descriptor.scriptSetup.content;
  const stripCalls = [];
  let refuse = null;
  const stub = { value: -200 };
  const modules = {
    vue: {
      computed: fn => ({ get value() { return fn(); } }),
      ref: value => ({ value }), watch: () => {}, nextTick: async () => {}, onBeforeUnmount: () => {},
    },
    '~/composables/useLiveMeters': {
      useMixerMeter: () => ({ peak: stub, rms: stub, truePeak: stub, kwMs: stub }), lufsFromKwMs: () => -200,
    },
    '~/composables/useOutputTarget': { useOutputTarget: () => ({ meterMode: { value: 'PEAK' } }) },
    '~/utils/meterScale': {
      FADER_MIN_DB: -60, FADER_MAX_DB: 12, METER_MAX_DB: 0, METER_TRACK_PCT: 83, formatMeterLabel: () => '',
    },
  };
  const runStrip = bus => {
    const ctx = vm.createContext({
      require: name => modules[name] || {},
      defineProps: () => ({ bus }),
      defineEmits: () => (...args) => stripCalls.push(['emit', ...args]),
      useLocalization: () => ({ t: key => key }),
      useLiveplayServer: () => ({
        async patchBus(id, patch) {
          stripCalls.push(['patch', id, patch]);
          if (refuse) throw new Error(`409 Conflict — {"error":"${refuse}"}`);
        },
      }),
      useProject: () => ({ saveProject: () => { stripCalls.push(['save']); return Promise.resolve(true); } }),
      setTimeout: () => 1, clearTimeout: () => {},
      exports: {},
    });
    vm.runInContext(ts.transpileModule(strip, {
      compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2022 },
    }).outputText + '\n;globalThis.__probe = { renumbering, numberInput, numberError };', ctx);
    return ctx;
  };
  const typeNumber = async (ctx, text) => {
    await ctx.startRenumber();
    ctx.__probe.numberInput.value = { value: text, select() {} };
    await ctx.commitRenumber();
  };

  let s = runStrip({ id: 'drums', number: 3, master: false, preview: false });
  await typeNumber(s, '7');
  assert.deepEqual(JSON.parse(JSON.stringify(stripCalls)), [['patch', 'drums', { number: 7 }], ['save']],
                   'a free number is patched, then saved');
  assert.equal(s.__probe.numberError.value, '');
  stripCalls.length = 0;
  refuse = "bus number 1 is taken by 'Dev'";
  await typeNumber(s, '1');
  assert.deepEqual(stripCalls.map(c => c[0]), ['patch'], 'a refused number is not saved');
  assert.equal(s.__probe.numberError.value, "bus number 1 is taken by 'Dev'",
               "the refusal, naming the bus that has the number, is shown on the strip");
  assert.equal(s.__probe.renumbering.value, false, 'the field closes either way');
  refuse = null;
  stripCalls.length = 0;
  await typeNumber(s, '3');
  await typeNumber(s, '  ');
  assert.deepEqual(stripCalls, [], 'the same number, or nothing typed, sends nothing');
  s = runStrip({ id: 'master', number: null, master: true, preview: false });
  await s.startRenumber();
  assert.equal(s.__probe.renumbering.value, false, 'a role holder with no number has nothing to renumber');
  console.log('PASS: a strip renumbers and saves; a refused number saves nothing and says why on the strip.');
})().catch(error => { console.error(error); process.exitCode = 1; });

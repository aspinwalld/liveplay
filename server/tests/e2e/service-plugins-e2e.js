// The service-plugin framework (OSC WP2) in a real server: plugins start once
// the control server is listening and stop, their threads joined, before it
// stops; a plugin that fails while being created, started or stopped is
// logged, and the server runs and quits as if it were not there.
//
// It needs a server built with the test plugin:
//   cmake -S server -B server/build-svc -DLIVEPLAY_TEST_SERVICE_PLUGIN=ON ...
// and, optionally, an ordinary build to check that one starts only the OSC
// plugin (OSC WP5), off. In the test build the OSC plugin comes first and the
// test plugin second.
//
// usage: node service-plugins-e2e.js <port> <testPluginServerExe> [plainServerExe]
//        (never 4480: that may be the live app)
const fs   = require('fs');
const os   = require('os');
const path = require('path');
const { spawn, execFile } = require('child_process');

const PORT = process.argv[2];
if (!PORT || PORT === '4480' || !process.argv[3]) {
  console.error('usage: node service-plugins-e2e.js <port other than 4480> <testPluginServerExe> [plainServerExe]');
  process.exit(2);
}
// Resolved, because `start` on Windows reads a forward slash as a switch.
const TEST_EXE  = path.resolve(process.argv[3]);
const PLAIN_EXE = process.argv[4] ? path.resolve(process.argv[4]) : null;
const BASE = `http://127.0.0.1:${PORT}`;

let failures = 0;
const ok = (name, pass, detail = '') => {
  console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}   ${detail}`);
  if (!pass) failures++;
};
const sleep = ms => new Promise(r => setTimeout(r, ms));

async function status(p) {
  try { return (await fetch(BASE + p)).status; } catch { return 0; }
}

// Launched the way the app launches it. On Windows that means a console window
// of its own, because closing that window is what a clean stop goes through.
async function startServer(exe, dataDir, logFile, env) {
  const pidFile = path.join(dataDir, 'pid.json');
  const args = ['--port', PORT, '--bind', '127.0.0.1', '--data-dir', dataDir, '--pidfile', pidFile];
  const opts = { detached: true, env: { ...process.env, ...env } };
  if (process.platform === 'win32') {
    spawn('cmd.exe', ['/c', 'start', '', '/D', path.dirname(exe), exe, ...args],
          { ...opts, stdio: 'ignore', windowsHide: false }).unref();
  } else {
    const log = fs.openSync(logFile, 'a');
    spawn(exe, args, { ...opts, stdio: ['ignore', log, log] }).unref();
  }
  for (let i = 0; i < 100; i++) {
    try { return JSON.parse(fs.readFileSync(pidFile, 'utf8')).pid; } catch { await sleep(100); }
  }
  throw new Error('the server never wrote its pidfile');
}
const isAlive = (pid) => { try { process.kill(pid, 0); return true; } catch { return false; } };
const logsText = (dataDir, logFile) => {
  const files = [logFile];
  const dir = path.join(dataDir, 'logs');
  if (fs.existsSync(dir)) files.push(...fs.readdirSync(dir).map(f => path.join(dir, f)));
  return files.filter(f => fs.existsSync(f)).map(f => fs.readFileSync(f, 'utf8')).join('\n');
};
// A clean stop. On Windows, node's kill() is a hard terminate and taskkill can't
// politely close a console process, so this joins the server's console and
// sends the Ctrl+Break its handler shuts down on.
const askToQuit = (pid) => new Promise((resolve) => {
  if (process.platform !== 'win32') {
    try { process.kill(pid, 'SIGTERM'); } catch { /* gone */ }
    resolve();
    return;
  }
  const script = `
    Add-Type -Namespace LivePlayTest -Name Console -MemberDefinition '
      [DllImport("kernel32.dll")] public static extern bool FreeConsole();
      [DllImport("kernel32.dll")] public static extern bool AttachConsole(uint id);
      [DllImport("kernel32.dll")] public static extern bool SetConsoleCtrlHandler(IntPtr h, bool add);
      [DllImport("kernel32.dll")] public static extern bool GenerateConsoleCtrlEvent(uint ev, uint group);
    '
    [LivePlayTest.Console]::FreeConsole() | Out-Null
    if (-not [LivePlayTest.Console]::AttachConsole(${Number(pid)})) { exit 1 }
    [LivePlayTest.Console]::SetConsoleCtrlHandler([IntPtr]::Zero, $true) | Out-Null
    [LivePlayTest.Console]::GenerateConsoleCtrlEvent(1, 0) | Out-Null
  `;
  execFile('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', script],
           { windowsHide: true }, () => resolve());
});
const crashLogs = (dirs) => dirs.flatMap((d) => {
  const logs = path.join(d, 'crash-logs');
  return fs.existsSync(logs) ? fs.readdirSync(logs).map(f => path.join(logs, f)) : [];
});

// The position of each text in the log, in the order given; -1 for a missing one.
const positions = (log, texts) => texts.map(t => log.indexOf(t));
const inOrder = (log, texts) => {
  const at = positions(log, texts);
  return at.every((p, i) => p >= 0 && (i === 0 || p > at[i - 1]));
};
// The log line that carries this text, for a failure's detail.
const lineWith = (log, text) => log.split(/\r?\n/).find(l => l.includes(text)) || '(not logged)';

// Start a server, let `during` check it while it runs, quit it, and hand the
// whole log to `after`.
async function run(label, exe, env, during, after) {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'liveplay-services-'));
  const dataDir = path.join(root, 'data');
  fs.mkdirSync(dataDir);
  const logFile = path.join(root, 'server.log');
  const before = crashLogs([dataDir, path.dirname(exe)]);
  let pid = 0;
  try {
    pid = await startServer(exe, dataDir, logFile, env);
    let up = false;
    for (let i = 0; i < 100 && !up; i++) { up = (await status('/api/health')) === 200; if (!up) await sleep(100); }
    ok(`${label}: the server answers`, up);
    await sleep(300);   // let a plugin's worker tick
    await during(logsText(dataDir, logFile));

    const asked = Date.now();
    await askToQuit(pid);
    for (let i = 0; i < 150 && isAlive(pid); i++) await sleep(100);
    ok(`${label}: it quits`, !isAlive(pid), `${Date.now() - asked} ms`);
    const log = logsText(dataDir, logFile);
    ok(`${label}: the shutdown ran to the end`, log.includes('Bye.'));
    const fresh = crashLogs([dataDir, path.dirname(exe)]).filter(f => !before.includes(f));
    ok(`${label}: no crash log was written`, fresh.length === 0, fresh.join(', '));
    await after(log);
  } catch (e) {
    ok(`${label}: ran to the end`, false, e?.stack ?? String(e));
  } finally {
    if (pid && isAlive(pid)) { try { process.kill(pid); } catch { /* gone */ } }
    await sleep(300);
    if (failures) console.log(`${label}: server files kept in ${root}`);
    else { try { fs.rmSync(root, { recursive: true, force: true }); } catch { /* in use */ } }
  }
}

(async () => {
  // A request that does real work, to show the server is whole, not only up.
  const serves = async (label) =>
    ok(`${label}: it serves the API`, (await status('/api/state/summary')) === 200);

  if (PLAIN_EXE) {
    await run('plain build', PLAIN_EXE, {},
      async (log) => {
        ok('plain build: the OSC plugin is started, and is off',
           inOrder(log, ['Control server listening on', 'OSC: off. Settings > OSC turns it on.',
                         "Service plugin 'osc' started."]),
           lineWith(log, "Service plugin 'osc'"));
        await serves('plain build');
      },
      async (log) => {
        // Off, it has nothing of its own to stop, so only the registry says so.
        ok('plain build: it is stopped before the control server stops',
           inOrder(log, ["Service plugin 'osc' stopped.", 'Control server stopped.', 'Bye.']),
           JSON.stringify(positions(log, ["'osc' stopped.", 'Control server stopped.', 'Bye.'])));
        const others = log.split(/\r?\n/).filter(l => /Service plugin /.test(l) && !l.includes("'osc'"));
        ok('plain build: no other plugin is started or stopped', others.length === 0, others.join(' | '));
      });
  } else {
    console.log('SKIP  plain build: no plain server given');
  }

  await run('test plugin', TEST_EXE, { LIVEPLAY_TEST_SERVICE: '' },
    async (log) => {
      ok('test plugin: started once the control server is listening, after the OSC plugin',
         inOrder(log, ['Control server listening on', "Service plugin 'osc' started.",
                       'Test service: worker thread running.', "Service plugin 'test' started."]),
         lineWith(log, "Service plugin 'test'"));
      await serves('test plugin');
    },
    async (log) => {
      ok('test plugin: its thread is joined, then it is stopped, before the control server stops',
         inOrder(log, ['Test service: worker thread finished.', 'Test service: worker thread joined after',
                       "Service plugin 'test' stopped.", 'Control server stopped.', 'Bye.']),
         JSON.stringify(positions(log, ['worker thread finished', 'worker thread joined', "'test' stopped.",
                                        'Control server stopped.', 'Bye.'])));
      ok('test plugin: the plugins stop in the reverse of their start order',
         inOrder(log, ["Service plugin 'test' stopped.", "Service plugin 'osc' stopped.", 'Control server stopped.']),
         JSON.stringify(positions(log, ["'test' stopped.", "'osc' stopped.", 'Control server stopped.'])));
      const ticks = /worker thread joined after (\d+) tick/.exec(log);
      ok('test plugin: its worker ran while the server did', ticks && Number(ticks[1]) >= 2, ticks ? ticks[0] : '');
    });

  await run('start throws', TEST_EXE, { LIVEPLAY_TEST_SERVICE: 'throw-start' },
    async (log) => {
      const text = "Service plugin 'test' failed to start and is disabled: the test service failed to start on purpose";
      ok('start throws: logged as an error', /\[ERROR\]/.test(lineWith(log, text)), lineWith(log, text));
      ok('start throws: the thread it had started is joined',
         inOrder(log, ['Test service: worker thread finished.', 'Test service: worker thread joined after']));
      await serves('start throws');
    },
    async (log) => ok('start throws: nothing is stopped twice', !log.includes("Service plugin 'test' stopped.")));

  await run('stop throws', TEST_EXE, { LIVEPLAY_TEST_SERVICE: 'throw-stop' },
    async () => serves('stop throws'),
    async (log) => {
      const text = "Service plugin 'test' failed while stopping: the test service failed to stop on purpose";
      ok('stop throws: logged as an error, and the shutdown carries on',
         /\[ERROR\]/.test(lineWith(log, text)) && inOrder(log, [text, 'Control server stopped.', 'Bye.']),
         lineWith(log, text));
    });

  await run('create throws', TEST_EXE, { LIVEPLAY_TEST_SERVICE: 'throw-create' },
    async (log) => {
      const text = 'Service plugin #2 is disabled: the test service could not be created on purpose';
      ok('create throws: logged as an error', /\[ERROR\]/.test(lineWith(log, text)), lineWith(log, text));
      ok('create throws: the plugin before it still started', log.includes("Service plugin 'osc' started."),
         lineWith(log, "Service plugin 'osc'"));
      await serves('create throws');
    },
    async () => {});

  console.log(failures ? `\n${failures} check(s) failed` : '\nAll checks passed');
  process.exit(failures ? 1 : 0);
})();

# OSC interface: implementation guide

> **Status: approved plan, revision 2 (2026-12-01).** For coding agents building LivePlay's OSC
> interface across several sessions. Assume you remember nothing: everything you need is here or linked. The
> *what* and *why* are in [OSC_OVERVIEW.md](OSC_OVERVIEW.md); decision ids (D-nn) refer to its log. Target release
> **2.7.0**, developed on branch `feat/osc`, cut from `main` (`v2.6.0`, `13eca7a`).

## 0. Ground rules

- Work one **work package** (§6) per session unless told otherwise. Each WP ends green and independently useful.
- Don't commit, push or create branches without the user's say-so. Don't change behaviour outside your WP's
  scope.
- LivePlay ships on Windows, macOS (x64, arm64) and Linux. The dev machine is Windows: say which platforms you
  verified and which you reasoned about, never imply coverage you didn't run.
- Never rewrite file contents with PowerShell (`Set-Content`/`Out-File` have damaged files here before: BOMs,
  mangled em-dashes). Use the editor tools.
- Test servers: `liveplay-server --port <spare> --data-dir <scratch>`; **never port 4480** (the user's own
  LivePlay may be running there), never the dev Electron app beside the installed one.
- If something in the code contradicts this guide, stop and report it rather than working around it.

## 1. Required reading

Read in this order before writing code.

| # | File | Why |
|---|---|---|
| 1 | `docs/osc/OSC_OVERVIEW.md` | Design, address principles, decisions |
| 2 | `docs/osc/_discovery-notes.md` | Findings with file:line references, prior-art facts |
| 3 | `docs/README.md`, `docs/OWNERSHIP_MODEL.md` | Persistence tiers (OSC settings are **server** tier) |
| 4 | `docs/EVENT_PLUGINS.md` | The existing plugin model, threading rules, compatibility rules (§8 applies to OSC addresses) |
| 5 | `server/README.md` "Threads and real-time boundaries" | What may never block |
| 6 | `docs-site/public/api/reference.json` + `docs-site/scripts/check-api-reference.mjs` | The API catalog OSC must cover, and how it is held to the source |
| 7 | `server/src/net/control_server.cpp`: `AuthGuard` (:90), `ClientSession` (:145), `access_for` (:819), `api_token_forbidden` (:908), `before_handle` (:977), `broadcast_loop` (:1170), `broadcast_doc_patch` (:1481), `handle_ws_message` (:1869), `bus_gain` (:2154), `/ws` route (:5949) | Where frames come from, how auth works |
| 8 | `server/include/liveplay/events/osc.hpp`, `server/src/events/osc.cpp` | The existing OSC codec (messages only) |
| 9 | `client/app/components/MixerStrip.vue:277-304`, `client/app/utils/meterScale.ts` | The live + settle fader pattern (D-15); the fader law (−60..+12 dB, linear) |
| 10 | `server/tests/e2e/README.md` | How integration suites are run |
| 11 | `../companion-module-liveplay-liveplay/src/main.ts:423-620` (separate repo) | A working consumer that rebuilds state from the same frames |

Line numbers are for `13eca7a`; search by name if they have moved.

## 2. Layout

### New files

```
server/include/liveplay/osc/            pure OSC library: no LivePlay dependencies
  codec.hpp        messages + bundles, all OSC 1.0/1.1 types (i f s b h t d S c r m T F N I)
  framing.hpp      SLIP (RFC 1055, double END) and int32 length-prefix stream framers; first-byte detector
  pattern.hpp      OSC 1.0 pattern matcher + OSC 1.1 "//"
server/src/osc/                         its implementation (library target liveplay-osc-core)

server/include/liveplay/plugins/
  service.hpp      ServicePlugin interface and ApiClient interface (§4)
  registry.hpp     ServiceRegistry (start, stop, settings, status) and the builtin list
server/src/plugins/
  registry.cpp     builtin service plugins list (like events/builtin_plugins.cpp) and the registry
  test_service.cpp a plugin with a worker thread only, built with -DLIVEPLAY_TEST_SERVICE_PLUGIN=ON
  osc/             the OSC service plugin (library target liveplay-osc-plugin)
    plugin.cpp       lifecycle, config apply, status
    settings.cpp     the osc settings as the plugin reads them; allow-list networks and admission
    clients.cpp      client table: admission, cap, leases, roles, error budget (no sockets; unit-tested)
    shared.cpp       what the network and dispatch threads share: settings, clients, counters
    net.cpp          UDP socket, TCP acceptor and sessions, framing, rebind and retry, the lease sweep; the
                     flush to subscribers and destinations, and finding a destination's host
    lanes.cpp        each client's messages in order, several clients in parallel
    replies.cpp      /liveplay/reply/... messages
    dispatch.cpp     address resolution, patterns (D-12), the session addresses, running handlers, replies
    address_map.cpp  loads the embedded osc.json: lookups, placeholders, which addresses a pattern could reach
    args.cpp         the trigger rule, keyed parameters, coercion (§3.2)
    space.cpp        the show as one message sees it: cue numbers, carts, buses, a pattern's targets
    handlers.cpp     the handler table, checked against osc.json; the API's answers as outcomes; fades
    handlers_*.cpp   one file per area: transport, cue, cart, bus, master (and Preview), project, the queries
                     (query); later (what later WPs answer until then)
    tunnel.cpp       /liveplay/api and its deny-list (§3.5)
    state.cpp        state model: the session's frames, the show's document kept until one changes it, the
                     sequencer's wait, /liveplay/notify/<op>
    values.cpp       values as OSC gives them: cue numbers, trimmed length, time text, dB and fader travel
    subs.cpp         subscriptions, broadcast destinations, rate classes, coalescing, what each flush sends
    watch.cpp        reads what subscribers are sent: after a frame, at the time rate while a cue is on air,
                     and every second
    control.cpp      continuous-control coalescing and the live + settle writer (D-15)
server/include/liveplay/net/api_client_local.hpp
server/src/net/api_client_local.cpp     in-process ApiClient: loopback REST + virtual session

server/tests/osc_*_test.cpp             CTest unit suites (codec, framing, pattern, clients, lanes, address, coerce, state, subs)
server/tests/service_registry_test.cpp  CTest unit suite for the service-plugin registry
server/tests/service_principal_test.cpp CTest unit suite for the in-memory service principal
server/tests/server_config_test.cpp     CTest unit suite for liveplay.json's `osc` object
server/tests/e2e/lib/osc.js             tiny OSC encoder/decoder for Node tests (no npm dependency)
server/tests/e2e/lib/osc-harness.js     what the OSC suites from WP6 on share: a scratch server, REST, OSC clients
server/tests/e2e/osc-*.js               integration suites (§8)
server/tests/e2e/service-plugins-e2e.js the registry in a real server (needs the test-plugin build)
server/tests/e2e/osc-apiclient-e2e.js   the ApiClient in a real server, through the test plugin (same build)

docs-site/public/api/osc.json           the address map and catalog classification (§5)
docs-site/scripts/check-osc-map.mjs     the parity check (§5)
docs-site/scripts/check-osc-map.test.mjs  its teeth-checks (§5.2)
```

### Files that may be touched (only for the WP named)

| File | WP | Change |
|---|---|---|
| `server/CMakeLists.txt` | 1, 2, 3, 4, 5, 6, 7, 8 | New targets; embed `osc.json` (6); tests |
| `server/include/liveplay/events/osc.hpp`, `server/src/events/osc.cpp` | 1 | Become thin forwards to `liveplay/osc/codec.hpp`; event plugins must behave identically |
| `server/src/main.cpp` | 2, 3, 4 | Start service plugins after `ControlServer::start()`, stop them before it stops (2); hand them the real `ApiClient` (3); their settings source, and the registry to the control server (4) |
| `server/include/liveplay/net/control_server.hpp`, `server/src/net/control_server.cpp` | 3, 4, 4b | Virtual sessions; WS-command entry without a socket; `GET /api/osc/status`; `POST /api/buses/<id>/send` and bus `number` in the bus routes (4b) |
| `server/include/liveplay/core/user_store.hpp`, `server/src/core/user_store.cpp` | 3 | In-memory service principal |
| `server/include/liveplay/core/server_config.hpp`, `server/src/core/server_config.cpp` | 4 | Structured `osc` object; live apply |
| `server/include/liveplay/core/project_state.hpp`, `server/src/core/project_state.cpp` | 4b | Bus `number` only (see "must not be touched") |
| `client/app/components/MixerStrip.vue`, `BusMenu.vue`, `client/app/types/project.ts`, `client/locales/*.json`, `client/tests/mixer-regression-tests.js` | 4b | The number on the strip; Renumber in the strip menu |
| `docs-site/scripts/check-api-reference.mjs` | 6 | A service plugin's `{"type", …}` is a WebSocket command it sends, not a frame the server emits; each must be a command the server takes |
| `docs-site/public/api/reference.json` | 4, 4b, 5, 8 | Catalog the new routes (`check-api-reference.mjs` requires it); the OSC plugin's `status` (5), with its subscriptions and destinations (8) |
| `server/tests/e2e/server-config-e2e.js`, `server/tests/e2e/README.md` | 4, 5, 6, 7, 8 | The `osc` object (4); the real plugin in a release build (5); the README's rows for WP6's suites (6), what WP7 adds to them (7), and WP8's suites (8) |
| `client/app/components/SettingsPane*.vue`, `client/locales/*.json`, `client/tests/settings-form-placement-tests.js` | 11 | Settings > OSC |
| `.github/workflows/*.yml` | 12 | One job running the Node checks, added at the end of the OSC work (D-32); **ask the user first** |
| `docs/README.md`, `docs-site/app/data/releases.ts` | 12 | Index entry, 2.7 notes |

### Files that must not be touched

`server/src/audio/**`, `server/include/liveplay/audio/**` (engine, render thread, DSP); `server/src/core/project_state.cpp`
and its header **except in WP4b** (bus numbers; anything else there: stop and ask); `server/src/events/dispatcher.cpp`
and the event plugins' behaviour; the project file format beyond the additive bus `number` (WP4b); the semantics
of any existing REST route or WS message; the Companion module repository.

**Isolation rule (enforced):** nothing under `server/src/plugins/osc/` or `server/src/osc/` may include
`liveplay/core/*`, `liveplay/audio/*`, `liveplay/net/*` or `crow*`. The plugin target links only
`liveplay-osc-core`, nlohmann/json, asio and the `ApiClient` interface. `check-osc-map.mjs` greps for violations.

## 3. Behaviour reference

Everything here is normative. The overview gives the reasons.

### 3.1 Addresses

- Root `/liveplay/`. Address parts are matched case-sensitively.
- `<cue>` resolves in this order: `selected`, `next`, `current`, else a dotted on-screen index path
  `^[0-9]+(\.[0-9]+)*$`. Convert to the API's zero-based path by subtracting the show's
  `settings.indexDisplayStart` (0 if absent) from each part; a part that goes negative is "no such item".
  `next` = `summary.next.itemUuid`; `current` = the `playing[]` entry with the highest `triggerSeq` that is not
  `fading_out`, else a paused one (the Stop Current rule, `POST /api/transport/stop_current` notes).
- `/liveplay/cue_id/<uuid>/…` accepts any uuid made of OSC-legal characters; others are reachable only through
  the tunnel.
- Carts (D-24): `/liveplay/cart/<p>.<c>/…` and `/liveplay/cart/page/<p>/<c>/…` take 1-based page (tab order)
  and position → API `/api/transport/cart/<p-1>/<c-1>/…`; `/liveplay/cart/slot/<slot>/…` takes the API's raw
  slot 0..6399 unchanged. `/liveplay/cart/<integer>/…` (no dot) answers an error naming the three forms. Every
  cart leaf exists under all three forms. Carts take the cue verbs and leaves except `arm`, `select`, `armed`,
  `selected` and `number` (the cart wall is outside the playlist's selection and Up Next), plus `bind`, `clear`
  (D-31).
- Buses (D-26): `/liveplay/bus/<bus>/…` resolves a number against each bus's saved `number`; `master` and `preview`
  resolve to the bus whose `master` / `preview` flag is true (not the bus whose *id* is `"master"`; roles can
  move). `/liveplay/bus_id/<id>/…` resolves by id. In sends, `<dest>` uses the same rules.
- EQ bands, master output channels and meter lanes are 1-based (D-25): `<band>` k → `dsp.eq[k-1]`, `<out>` n →
  API channel `n-1`, `<lane>` n → lane `n-1`.
- Placeholder names are distinct per meaning (`<slot>`, `<out>`, `<lane>`, never a shared `<n>`); `osc.json`
  declares each with the pattern one address part must match.
- Numbers are always produced from current state: after a reorder, the push of `…/number` for affected cues and
  `/liveplay/cuelist/changed` tells subscribers addresses moved.

### 3.2 Argument rules

| Address kind | No args | One arg | More |
|---|---|---|---|
| State leaf | read | write (coerced to the leaf's type) | error |
| Trigger | fire | `I`, `T`, non-zero number, non-empty string → fire; `0`, `0.0`, `F`, `N` → ignore (button release) | keyed pairs: `,s<key> <value>…`, e.g. `,sf fade 2.5` |
| Value address (`seek`, `select/step`, `project/load`) | error (or read where readable) | the value; `0` is a value | error |

Coercion: `f`/`d`/`i`/`h` interchangeable for numbers; booleans accept `T F`, numbers (0 = false), strings
`true false on off yes no 1 0`; NaN/±inf are refused (`opt_number_invalid` precedent). Out-of-range values are
clamped by the API exactly as REST clamps them; the pushed value is the effective one.

### 3.3 Patterns

- Full OSC 1.0 patterns (`? * [] [!] {}`) and OSC 1.1 `//`, matched per address part against the **current**
  address space (`*` never crosses `/`; it does cross `.`, so `/liveplay/cue/*/…` matches every depth).
- **Single-target verbs** refuse a pattern that matches more than one target, and fire nothing (D-12):
  `play`, `arm`, `select`, `preview`, `seek`, `bind`, `/liveplay/project/load`, `/liveplay/api`. Error message
  names the count.
- Everything else (stop, pause, resume, mute, gain, any leaf read or write) applies to every match, in playlist /
  mixer order.

### 3.4 Replies

- Leaf reads and writes: the value on the same address, to the requester (and pushed to subscribers).
- Errors: `/liveplay/reply/<the address after /liveplay/> ,s <json>` (`/liveplay/cue/*/play` →
  `/liveplay/reply/cue/*/play`; an address outside `/liveplay/` is appended whole) with
  `{"address": "<as sent>", "status": "error", "data": {"message": "...", "http": 409}}` (`http` only when the
  API answered). Always sent to allowed clients; rate-limited to 20/s per client, excess counted and logged once.
- Structured reads (`/liveplay/state`, `/cuelist`, `/buses`, `/cart/pages`, `/tabs`, `/engine/stats`,
  `/health`, `/whoami`) and the tunnel: `/liveplay/reply/<address> ,s {"address","status":"ok","data":…}`.
- `ok` for commands only after `/liveplay/alwaysReply ,i 1`.
- A UDP reply that won't fit 8 KiB is refused with an error telling the client to use TCP.
- Clients outside the allow-list get nothing, ever.

### 3.5 Tunnel

`/liveplay/api ,ss method path` or `,sss method path json`. Refuses (error, no request made) any path that
`api_token_forbidden()` would refuse, any Admin route (`access_for`), `PUT /api/events/connections`, and
`/api/osc/*` itself. Implement the deny-list as data shared with `check-osc-map.mjs` (it is the `excluded` set in
`osc.json`), plus a test asserting it covers everything `api_token_forbidden()` lists. Reply:
`/liveplay/reply/api ,s {"address":"/liveplay/api","status":"ok"|"error","data":{"http":200,"body":…}}`.

### 3.6 Feedback model

- State comes from the virtual session's frames: `playback_snapshot` (seed), `cue_state`, `meters`, `doc_patch`,
  plus REST reads on demand (`/api/state/summary`, `/api/buses`, `/api/project/header`,
  `/api/project/items?…`). Re-read the summary 50 ms (debounced) after any `cue_state`/`doc_patch` that can
  change `next`, `playing[]` names/durations, carts or buses: the stream does not carry derived Up Next
  (`next_item_set` covers only the armed override).
- Re-fetch the document (paged items) on `project_changed`, `item_*`, `items_reordered`, `tabs_changed`.
- Times: `elapsed`/`remaining` from `meters.items[].playhead_seconds` with the item's in/out points (the
  summary's `elapsedSec`/`remainingSec` semantics); `progress = elapsed / duration`.
- Every `doc_patch` op is also forwarded as `/liveplay/notify/<op> ,s <json>` (the frame minus `type`), except the
  connection-scoped ones (`meter_hz_changed`, `prefs_changed`, `client_views`, `client_view_id`).
- `cue_state` can miss a transition shorter than one broadcast tick (documented API behaviour); the debounced
  summary re-read is what corrects it.

### 3.7 Subscriptions and broadcast

- `/liveplay/subscribe ,s pattern [,i hz]`: the rate applies to time and meter classes of that subscription,
  clamped to 1..`meterHz`. Snapshot of every currently matching leaf, then changes.
- Meter class leaves (`/liveplay/meter/…`) are matched only by a pattern whose literal prefix includes
  `/liveplay/meter/`.
- Lease: UDP clients expire 30 s (config `leaseSeconds`) after their last packet; TCP on disconnect.
- Flush: every 20 ms, per client, send the dirty leaves (latest value), state before time before meter; stop at
  the client's byte budget and carry the rest (dirty flags keep only the newest value, so nothing grows).
- Broadcast destinations (config) are permanent subscriptions with their own format options; a client and a
  destination at the same `ip:port` are merged so nothing is sent twice.

### 3.8 Continuous controls (D-15)

For `bus/<bus>/{gain,fader,pan}`, `bus/<bus>/send/<dest>/{level,fader}`, `bus/<bus>/dsp/**`, `master/gain`,
`master/fader`:

1. Keep only the newest value per target; apply at most every 20 ms.
2. Apply live: gain/fader → `POST /api/mixers/<mixerId>/gain` (mixerId from `GET /api/buses`); pan →
   `POST /api/buses/<id>/pan`; DSP → `POST /api/buses/<id>/dsp` (partial object); master → `POST
   /api/master/gain` (it is already live); sends → `POST /api/buses/<id>/send {id, levelDb}` (added in WP4b,
   D-23).
3. 250 ms after the last value for that target, one `PATCH /api/buses/<id>` with the settled value(s).
4. Discrete leaves (mute, pfl, output, names, EQ type/on) go straight to `PATCH`/their route.

### 3.9 Identity and auth

- Login off: the `ApiClient` sends no credential; allowed clients act as an operator.
- Login on: the plugin's own feed uses the in-memory service principal. A client that sent
  `/liveplay/connect ,s <token>` has its commands sent with `Authorization: Bearer <token>`; until then its
  commands answer `denied`. Accept only API tokens (`Principal::is_api()`, D-28); verify on
  connect and on every command (revocation takes effect at once, as for WebSockets).
- Read-only allow-list entries: reads, subscriptions, ping only; everything else answers `denied`.

## 4. Interfaces (signatures only)

```cpp
// liveplay/plugins/service.hpp
namespace liveplay::plugins {
struct ApiResponse { int status = 0; nlohmann::json body; std::string error; };
class ApiClient {                       // the plugin's only window onto LivePlay
public:
    virtual ~ApiClient() = default;
    // REST through the front door. `bearer` overrides the service principal (per-OSC-client token);
    // `timeout` overrides the 2 s limit for this call (D-37).
    virtual ApiResponse request(std::string_view method, std::string_view path,
                                const nlohmann::json* body = nullptr,
                                std::string_view bearer = {},
                                std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;
    // A WebSocket command (e.g. set_next_item) as the API defines it.
    virtual ApiResponse command(const nlohmann::json& ws_message, std::string_view bearer = {}) = 0;
    // Frames exactly as a WebSocket session receives them. The callback must only enqueue: it may run
    // under ControlServer's ws_mutex. Returns a handle; destroy it to stop.
    virtual std::unique_ptr<void, void(*)(void*)> on_frame(std::function<void(std::string frame)> cb) = 0;
    virtual bool auth_required() = 0;
    virtual std::optional<bool> token_is_api(std::string_view bearer) = 0;   // nullopt = invalid
};
class ServicePlugin {
public:
    virtual ~ServicePlugin() = default;
    virtual std::string id() const = 0;                       // "osc"
    virtual void start(ApiClient& api, const nlohmann::json& config) = 0;
    virtual void apply_config(const nlohmann::json& config) = 0;   // live (D-20)
    virtual nlohmann::json status() const = 0;                // for GET /api/osc/status
    virtual void stop() = 0;
};
}
```

`service.hpp` names the frame handle `FrameSubscription` (the same `unique_ptr` type). `registry.hpp` (WP2) runs
the plugins, and its guarantees are what a plugin may rely on:

- Plugins start in list order once the control server is listening, and stop in reverse before it stops.
- The registry never makes two calls into one plugin at once (start, apply_config, status, stop share one lock).
  So a plugin must not, from inside those calls, make an API request that reaches its own registry entry.
- `stop()` is called exactly once after any `start()`, including one that threw, so a failed start can release
  what it had begun. The plugin is destroyed right after.
- A throw from the factory, `id()`, the settings source or `start()` is logged as an error and disables that
  plugin only. A throw from `apply_config()` is returned as the refusal, and the plugin keeps running. A throw
  from `status()` gives `{"error": …}`. A throw from `stop()` is logged, and the shutdown carries on.
- `ServiceRegistry::start_all(api, config_for)` reads each plugin's settings under that plugin's lock, just
  before its start. A change delivered through `apply_config(id, …)` while it starts therefore waits, and is
  never lost.
- Once `stop_all()` has begun, `apply_config()` and `status()` answer at once ("stopping with the server",
  nullopt) instead of queueing for the plugin's lock, so callers can't hold the shutdown off. `std::mutex` is
  not fair: in the WP2 hammer test, four callers held `stop_all()` off for up to 55 s on Windows (found in WP3).
- Ids are lowercase letters, digits and `-`, start with a letter, and are at most 32 characters, since the id
  becomes a settings key and a route segment.

What the `ApiClient` (`net/api_client_local.hpp`, WP3) does, beyond the signatures:

- `request()` is a real HTTP request to the control server's bind address (127.0.0.1 for a wildcard bind), so
  `AuthGuard` admits, refuses and masks it as it would a LAN client. The path is sent as given (percent-encode
  what needs it); one with spaces, control or non-ASCII characters is refused with status 0. Timeout 2 s, unless
  the call names its own (WP6: 25 s for the calls that may wait on a cue still decoding, and for the tunnel); the
  error then says what the limit was. A request that got no answer reports status 0 and is never retried, since
  it may have run, and its connection is not used again. Connections are kept open between requests (at most 8,
  each for at most 2 s idle, inside Crow's 5 s).
- Credential: the `bearer` argument when given; else, with the login on, the service principal (an API token
  named "OSC" that exists only in memory: `UserStore::issue_service_token`); with the login off, none.
- `command()` runs `ControlServer::run_command`: status 200 (body: the reply a socket would get, or null),
  400 (body: the socket's `{"type":"error"}` frame), 401 (no valid credential), 503 (server stopping). The four
  commands about one connection are refused (D-33).
- `on_frame()` registers a virtual session: a `playback_snapshot` within one broadcast tick, then every frame
  a socket with no meter rate or analyser of its own gets, in the same order, masked as for an API token
  (D-33). The callback runs under `ws_mutex` and may take only its own queue's lock. Destroying the handle
  removes the session; once that returns, no callback runs. Never destroy it from inside the callback or while
  holding the lock the callback takes.

What a plugin's settings are (WP4), beyond the signatures:

- `start()` and `apply_config()` are given the whole object in force: every member of §7 present, the stored
  value where it is valid and the default otherwise, list entries filled in the same way, and an empty `bind`
  replaced by the server's own `--bind` address. A plugin never needs the defaults or the file.
- `ServerConfig` has validated every value: ranges, address syntax, unique names. Addresses arrive canonical:
  CIDRs as networks (`10.0.0.20/32`), IPv6 in RFC 5952 form. What validation can't know (a port in use, an
  address not on this machine, a host name that doesn't resolve) is the plugin's to find out at run time.
- `apply_config()` is called after every PATCH that names `osc`, even when no member changed (so a save can
  retry after a refusal). It should compare and act only on what changed: rebind only when
  `port`/`bind`/`udp`/`tcp` changed. Throw only for settings it can't take; a refusal is reported to the admin
  in the PATCH response (`notAppliedLive`), and the settings stay stored for the next start.
- A run-time problem (the port is taken) belongs in `status()`, not in a throw: the settings were valid, and
  the plugin keeps running so the admin can fix them.

## 5. Parity contract

### 5.1 `docs-site/public/api/osc.json`

The address map and the catalog classification in one file. The server embeds it (WP6) and the docs site serves
it. Edit it by hand and keep its layout: one catalog entry per line, one address field per line.

```jsonc
{
  "version": 1,
  "placeholders": {                  // every <name> an address may use; pattern = what one address part accepts
    "<cue>": { "pattern": "selected|next|current|[0-9]+(\\.[0-9]+)*", "doc": "…" },
    "<address>": { "pattern": ".+", "rest": true, "doc": "…" }   // rest: spans parts; last part only
  },
  "forms": {                         // mirrors: every address under a key also exists under each listed prefix
    "/liveplay/cue/<cue>": ["/liveplay/cue_id/<uuid>"],
    "/liveplay/cart/<p.c>": ["/liveplay/cart/page/<p>/<c>", "/liveplay/cart/slot/<slot>"]
  },
  "catalog": {                       // EVERY key from reference.json: "METHOD /path", "ws:<type>", "frame:<type>", "patch:<op>"
    "POST /api/transport/go": { "status": "curated" },
    "GET /api/project": { "status": "tunnel", "note": "large: use TCP" },
    "ws:fade": { "status": "tunnel", "via": "POST /api/cues/<string>/fade" },
    "GET /api/clients": { "status": "excluded", "reason": "Administrator route; outside API-token parity (D-02)" },
    "POST /api/buses/<string>/pan": { "status": "internal", "reason": "Live path of /liveplay/bus/<bus>/pan while it moves (D-15)" },
    "frame:analyser": { "status": "deferred", "reason": "…" },
    "patch:item_added": { "status": "notify" }
  },
  "addresses": [
    { "address": "/liveplay/bus/<bus>/gain", "kind": "leaf", "type": "float", "unit": "dB", "class": "state",
      "writable": true, "continuous": true, "field": "gainDb", "handler": "bus.gain",
      "covers": ["PATCH /api/buses/<string>", "GET /api/buses/<string>", "patch:buses_patched", "ws:bus_gain",
                 "POST /api/mixers/<string>/gain"], "since": "2.7.0", "doc": "Live while moving, saved when still (D-15)" },
    { "address": "/liveplay/go", "kind": "trigger", "handler": "transport.go",
      "covers": ["POST /api/transport/go", "GET /api/transport/go", "ws:go"], "since": "2.7.0" }
  ]
}
```

| Catalog status | Meaning | Also needs |
|---|---|---|
| `curated` | Has its own addresses; at least one address covers it | — |
| `tunnel` | Reachable only through `/liveplay/api` | `via` (an HTTP key) when the key isn't an HTTP route |
| `excluded` | Not reachable over OSC. The excluded HTTP keys are the tunnel's deny-list (§3.5) | `reason` |
| `internal` | Used by the plugin itself (live paths, seed frames); HTTP ones stay reachable through the tunnel | `reason` |
| `notify` | A `doc_patch` op (or the frame) forwarded as `/liveplay/notify/<op>`; may also feed leaves | — |
| `deferred` | Planned for a later release; nothing may cover it yet | `reason` |

| Address kind | Behaviour | Fields |
|---|---|---|
| `leaf` | No args reads; one arg writes when `writable`; pushed to subscribers (§3.2) | `type` (`float int bool string enum any`), `class` (`state time meter`), `writable`; optional `unit`, `values` (enum), `continuous` (§3.8), `field` (the API field it reads or writes) |
| `trigger` | §3.2 trigger rule | optional `params` {key: type}, `single` |
| `value` | One required argument; `0` is a value; write-only | `args`; optional `unit`, `params`, `single` |
| `query` | No args; JSON answer on `/liveplay/reply/<address>` | — |
| `session` | This client's session: ping, connect, subscribe… | `args` |
| `tunnel` | `/liveplay/api` | `args`, `single` |
| `out` | Sent by LivePlay only | `args`; optional `class` when it reaches subscribers |

Every address also has `handler` (`area.name`; several addresses may share one), `covers` (the catalog keys it
uses or reports) and `since`; `doc` is optional. `args` is an OSC type-tag signature: `i f s b`, at most one
optional `[…]` group at the end, or `any`. `single` is set on exactly the D-12 verbs (§3.3).

### 5.2 `check-osc-map.mjs` must fail when

1. A `reference.json` key is missing from `osc.json.catalog`, or `catalog` has a key the reference doesn't.
2. A `curated` or `notify` key is not in any address's `covers`; an address `covers` a key that isn't `curated`,
   `internal` or `notify`; a `leaf`, `trigger`, `value` or `query` covers nothing.
3. An `excluded`, `internal` or `deferred` entry has no `reason`; a non-HTTP `tunnel` entry has no `via` naming a
   reachable HTTP key; a key other than a `doc_patch` op is `notify`.
4. The tunnel deny-list (the `excluded` HTTP keys) misses a route that `api_token_forbidden()` or `access_for()`
   (Admin) refuses, or one that `reference.json` marks Administrator or API token "No". The functions are read
   from `control_server.cpp` as exact (`path == "…"`) and prefix (`path.rfind("…", 0) == 0`) rules. A condition the
   check can't read fails the check instead of being skipped.
5. An address breaks the rules: not under `/liveplay/`; a part with a character OSC forbids or outside
   `A-Z a-z 0-9 _ . + -`; an undeclared or unused placeholder; after expanding `forms`, a duplicate or two
   addresses that can match one concrete address; a field missing or unexpected for its kind; `single` missing on a
   D-12 verb or set on anything else.
6. A file under `server/include/liveplay/osc/`, `server/src/osc/` or `server/src/plugins/osc/` includes
   `liveplay/core/`, `liveplay/audio/`, `liveplay/net/` or `crow` (§2).
7. (WP7) `osc.json`'s `settings` table (the show settings `/liveplay/project/setting/<key>` reaches) and
   `settingsExcluded` (with a reason each) don't together name every key of `settings_registry()` in
   `project_state.cpp`, exactly once; a setting's type, values, range, `nullable` or `writable` disagrees with the
   registry's kind (an enum's values and a number's clamp included); or an entry of the registry can't be read.

`check-osc-map.test.mjs` is the teeth-check. It breaks the real inputs in memory one way at a time, including the
three that matter most: a deleted catalog entry, a route added to the reference and a forbidden include. It
asserts that each run fails with a message naming the entry. Run it after the check. Then the server side:
`osc.json` is embedded at build time; at plugin start, every address's `handler` must be registered and every
registered handler must be used, else the plugin refuses to start and logs why (also a unit test).

### 5.3 Coverage matrix (generated)

Generated from `reference.json` at `13eca7a` by `docs/osc/_gen-parity-matrix.mjs`, whose map seeded `osc.json` in
WP0. **`osc.json` is authoritative** and the check enforces it. This table is a readable view and may lag it.
Classes: **C** curated address, **T** tunnel only, **X** excluded (reason given), **I** internal (used by the
bridge, not exposed), **D** deferred, **N** forwarded as `/liveplay/notify/<op>` (plus the curated leaves named).
"trigger" means the §3.2 trigger rule. Every non-excluded HTTP route is *also* reachable through the tunnel.

<!-- generated from reference.json: 207 entries; C=87 X=38 T=44 I=5 D=2 N=31 -->

#### Server and authentication

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/health` | `/liveplay/health` | none | `/liveplay/reply/health` JSON | C | v1 |
| `GET /api/whoami` | `/liveplay/whoami` | none | `/liveplay/reply/whoami` JSON | C | v1 |
| `GET /api/clients` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `GET /api/auth/status` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/auth/login` | — | — | Exchanges a password; OSC authenticates with `/liveplay/connect ,s <API token>` instead | X | — |
| `GET /api/auth/me` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `PUT /api/auth/me/avatar` | — | — | API tokens may not reach it (belongs to a person); outside parity (D-02) | X | — |
| `DELETE /api/auth/me/avatar` | — | — | API tokens may not reach it (belongs to a person); outside parity (D-02) | X | — |
| `POST /api/auth/logout_all` | — | — | API tokens may not reach it (belongs to a person); outside parity (D-02) | X | — |
| `PATCH /api/auth/required` | — | — | API tokens may not reach it (belongs to a person); outside parity (D-02) | X | — |

#### Users and API tokens

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/users` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `POST /api/users` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `PATCH /api/users/<string>` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `DELETE /api/users/<string>` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `GET /api/users/export` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `POST /api/users/import` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `GET /api/tokens` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `POST /api/tokens` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `PATCH /api/tokens/<string>` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `DELETE /api/tokens/<string>` | — | — | Administrator route; outside API-token parity (D-02) | X | — |

#### Configuration and preferences

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/prefs` | — | — | API tokens may not reach it (belongs to a person); outside parity (D-02) | X | — |
| `PATCH /api/prefs` | — | — | API tokens may not reach it (belongs to a person); outside parity (D-02) | X | — |
| `GET /api/server/config` | — | — | Administrator route; outside API-token parity (D-02); OSC settings themselves are edited in Settings > OSC | X | — |
| `PATCH /api/server/config` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `GET /api/ui/showmode` | `/liveplay/showmode` | none (read) | `,i` 0/1 on same address | C | v1 |
| `POST /api/ui/showmode` | `/liveplay/showmode`; `/liveplay/showmode/toggle` | `,i` 0/1; toggle: trigger | same address | C | v1 |
| `GET /api/ui/locale` | `/liveplay/locale` | none (read) | `,s` on same address | C | v1 |
| `POST /api/ui/locale` | `/liveplay/locale` | `,s` locale | same address | C | v1 |

#### Transport and selection

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/state/summary` | `/liveplay/state` | none | `/liveplay/reply/state` JSON (the summary); also feeds every state leaf | C | v1 |
| `POST /api/transport/go` | `/liveplay/go` | trigger | none (state leaves change) | C | v1 |
| `GET /api/transport/go` | `/liveplay/go` | trigger | none (same as POST) | C | v1 |
| `POST /api/transport/stop_all` | `/liveplay/stop_all`; `/liveplay/stop_all/cut` | trigger; keyed `,sf fade <s>` | none | C | v1 |
| `POST /api/transport/stop_current` | `/liveplay/stop_current`; `/liveplay/stop_current/cut` | trigger; keyed `,sf fade <s>` | none | C | v1 |
| `POST /api/transport/panic` | `/liveplay/panic` | trigger | none | C | v1 |
| `GET /api/selection` | `/liveplay/selection/{id,number,name}` | none (read) | `,s` on same address | C | v1 |
| `POST /api/selection` | `/liveplay/cue/<cue>/select`; `/liveplay/select/{next,previous}`; `/liveplay/select/step`; `/liveplay/selection/clear` | triggers; step `,i` delta (+ keyed `,ss scope show`) | `/liveplay/selection/*` | C | v1 |
| `POST /api/transport/arm_selected` | `/liveplay/cue/selected/arm` | trigger | `/liveplay/next/*` | C | v1 |
| `GET /api/transport/arm_selected` | `/liveplay/cue/selected/arm` | trigger | same as POST | C | v1 |
| `POST /api/transport/play_selected` | `/liveplay/cue/selected/play` | trigger | cue leaves | C | v1 |
| `GET /api/transport/play_selected` | `/liveplay/cue/selected/play` | trigger | same as POST | C | v1 |
| `POST /api/transport/pause_toggle` | `/liveplay/pause_toggle` | trigger | cue leaves | C | v1 |
| `GET /api/transport/pause_toggle` | `/liveplay/pause_toggle` | trigger | same as POST | C | v1 |
| `POST /api/transport/play_index` | `/liveplay/cue/<n.n>/play` | trigger | cue leaves | C | v1 |
| `POST /api/transport/cart/<int>/play` | `/liveplay/cart/slot/<slot>/play` | trigger | cart leaves | C | v1 |
| `GET /api/transport/cart/<int>/play` | `/liveplay/cart/slot/<slot>/play` | trigger | same as POST | C | v1 |
| `POST /api/transport/cart/<int>/stop` | `/liveplay/cart/slot/<slot>/stop`; `/stop/cut` | trigger; keyed `,sf fade <s>` | cart leaves | C | v1 |
| `POST /api/transport/cart/<int>/<int>/play` | `/liveplay/cart/{<p.c>,page/<p>/<c>}/play` | trigger | cart leaves | C | v1 |
| `GET /api/transport/cart/<int>/<int>/play` | `/liveplay/cart/{<p.c>,page/<p>/<c>}/play` | trigger | same as POST | C | v1 |
| `POST /api/transport/cart/<int>/<int>/stop` | `/liveplay/cart/{<p.c>,page/<p>/<c>}/stop` | trigger; keyed `,sf fade <s>` | cart leaves | C | v1 |

#### Projects

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/project` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; large: use TCP | T | v1 |
| `GET /api/project/header` | `/liveplay/project/{name,open,loading,version}` | none (read) | same address | C | v1 |
| `GET /api/project/items` | `/liveplay/cuelist` | none | `/liveplay/reply/cuelist` JSON (flattened: number, id, name, type, color, duration); large: TCP | C | v1 |
| `GET /api/project/progress` | `/liveplay/project/progress` | none (read) | `,f` 0..1 on same address | C | v1 |
| `POST /api/project/load` | `/liveplay/project/load` | `,s` server path | `/liveplay/reply/project/load` ok/error | C | v1 |
| `POST /api/project/close` | `/liveplay/project/close` | trigger | ok/error reply | C | v1 |
| `POST /api/project/save` | `/liveplay/project/save`; `/liveplay/project/save_as` | trigger; save_as `,s` path | ok/error reply | C | v1 |
| `PUT /api/project/document` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; large: use TCP | T | v1 |
| `POST /api/project/repair` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `PATCH /api/project/settings` | `/liveplay/project/setting/<key>` | value of the key's type | same address (read from header) | C | v1 |

#### Playlist items and carts

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `POST /api/project/items` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `PATCH /api/project/items/<string>` | `/liveplay/cue/<cue>/{name,color,volume}`; other fields tunnel | `,s` / `,s` / `,f` dB | same address | C | v1 |
| `DELETE /api/project/items/<string>` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/project/items/reorder` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/project/items/<string>/play` | `/liveplay/cue_id/<uuid>/play` | trigger | cue leaves | C | v1 |
| `GET /api/project/items/<string>/play` | `/liveplay/cue_id/<uuid>/play` | trigger | same as POST | C | v1 |
| `POST /api/project/items/by-index/<path>` | `/liveplay/cue/<n.n>/play` | trigger | cue leaves | C | v1 |
| `GET /api/project/items/by-index/<path>` | `/liveplay/cue/<n.n>/play` | trigger | same as POST | C | v1 |
| `POST /api/project/items/<string>/stop` | `/liveplay/cue/<cue>/stop`; `/stop/cut` | trigger; keyed `,sf fade <s>` | cue leaves | C | v1 |
| `POST /api/project/items/<string>/pause` | `/liveplay/cue/<cue>/pause` | trigger | cue leaves | C | v1 |
| `POST /api/project/items/<string>/resume` | `/liveplay/cue/<cue>/resume` | trigger | cue leaves | C | v1 |
| `POST /api/project/items/<string>/seek` | `/liveplay/cue/<cue>/seek` | `,f` seconds (value address) | cue time leaves | C | v1 |
| `POST /api/project/cart` | `/liveplay/cart/slot/<slot>/bind` | `,s` cue number or uuid | cart leaves | C | v1 |
| `GET /api/cart/pages` | `/liveplay/cart/pages` | none | `/liveplay/reply/cart/pages` JSON | C | v1 |
| `GET /api/project/tabs` | `/liveplay/tabs` | none | `/liveplay/reply/tabs` JSON | C | v1 |
| `PUT /api/project/tabs` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `GET /api/project/cart-keys` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `PUT /api/project/cart-keys` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `DELETE /api/project/cart/<int>` | `/liveplay/cart/slot/<slot>/clear` | trigger | cart leaves | C | v1 |

#### Audio devices and engine cues

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/devices` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/devices/open` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/devices/close` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `GET /api/cues` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level ids | T | v1 |
| `POST /api/cues` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `GET /api/cues/<string>` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `DELETE /api/cues/<string>` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `POST /api/cues/<string>/play` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level; project cues use `/liveplay/cue/…` | T | v1 |
| `POST /api/cues/<string>/stop` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `POST /api/cues/<string>/gain` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level; see `/liveplay/cue/<cue>/gain` | T | v1 |
| `POST /api/cues/<string>/fade` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `POST /api/cues/<string>/ltc` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |

#### Master and preview

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `POST /api/master/ceiling` | `/liveplay/master/ceiling` | `,f` dB | none: write-only, the API has no read | C | v1 |
| `GET /api/master/gain` | `/liveplay/master/gain`; `/liveplay/master/fader` | none (read) | `,f` dB / `,f` 0..1 | C | v1 |
| `POST /api/master/gain` | `/liveplay/master/gain`; `/gain/+`; `/gain/-`; `/liveplay/master/fader` | `,f` dB; `,f` delta dB; `,f` 0..1 | same addresses | C | v1 |
| `GET /api/master/limiter` | `/liveplay/master/limiter` | none (read) | `,i` 0/1 | C | v1 |
| `POST /api/master/limiter` | `/liveplay/master/limiter`; `/limiter/toggle` | `,i` 0/1; trigger | same address | C | v1 |
| `GET /api/master/channels/<int>/gain` | `/liveplay/master/channel/<out>/trim` | none (read) | `,f` dB | C | v1 |
| `POST /api/master/channels/<int>/gain` | `/liveplay/master/channel/<out>/trim` | `,f` dB | same address | C | v1 |
| `GET /api/preview` | `/liveplay/preview/{active,id,number}` | none (read) | same address | C | v1 |
| `POST /api/preview` | `/liveplay/cue/<cue>/preview` | trigger; keyed `,sf from <s>` | `/liveplay/preview/*` | C | v1 |
| `DELETE /api/preview` | `/liveplay/preview/stop` | trigger | `/liveplay/preview/*` | C | v1 |
| `POST /api/preview/mono` | `/liveplay/preview/mono`; `/mono/toggle` | `,i` 0/1; trigger | same address | C | v1 |
| `POST /api/monitor/mono` | `/liveplay/preview/mono` (alias route) | `,i` 0/1 | same address | C | v1 |

#### Buses, DSP and outputs

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/buses` | `/liveplay/buses` | none | `/liveplay/reply/buses` JSON; also feeds bus leaves | C | v1 |
| `GET /api/buses/<string>` | `/liveplay/bus/<bus>/…` leaves; `/liveplay/bus_id/<id>/…` | none (read) | same addresses | C | v1 |
| `POST /api/buses` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `PATCH /api/buses/<string>` | `/liveplay/bus/<bus>/{name,color,gain,fader,mute,pan,output/type,output/target,send/<dest>/{level,fader,tap},dsp/…}` | per leaf (see address map) | same addresses; continuous leaves use live + settle (D-15) | C | v1 |
| `DELETE /api/buses/<string>` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/buses/<string>/pan` | — | — | Live path of `/liveplay/bus/<bus>/pan` while it moves (D-15) | I | v1 |
| `POST /api/buses/<string>/dsp` | — | — | Live path of `/liveplay/bus/<bus>/dsp/…` while it moves (D-15) | I | v1 |
| `POST /api/buses/<string>/pfl` | `/liveplay/bus/<bus>/pfl`; `/pfl/toggle` | `,i` 0/1; trigger | same address | C | v1 |
| `POST /api/buses/pfl/clear` | `/liveplay/pfl/clear` | trigger | bus pfl leaves | C | v1 |
| `GET /api/outputs` | — | — | Administrator route; outside API-token parity (D-02) | X | — |
| `PUT /api/outputs` | — | — | Administrator route; outside API-token parity (D-02) | X | — |

#### Low-level mixer and routing

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/mixers` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `POST /api/mixers` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `DELETE /api/mixers/<string>` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `POST /api/mixers/<string>/gain` | — | — | Live path of `/liveplay/bus/<bus>/gain` and `/fader` while they move (D-15); also tunnel | I | v1 |
| `POST /api/mixers/<string>/mute` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level; buses use `/liveplay/bus/<bus>/mute` | T | v1 |
| `POST /api/routing/item_to_mixer` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `POST /api/routing/mixer_to_master` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `POST /api/routing/master_to_device` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; engine-level | T | v1 |
| `GET /api/engine/stats` | `/liveplay/engine/stats` | none | `/liveplay/reply/engine/stats` JSON | C | v1 |

#### Filesystem and media

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/fs/list` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |
| `POST /api/fs/mkdir` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |
| `POST /api/upload` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |
| `POST /api/copy_to_media` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |
| `GET /api/metadata` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `GET /api/waveform/<string>` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; large: use TCP | T | v1 |
| `GET /api/waveform_path` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; large: use TCP | T | v1 |
| `POST /api/waveform_generate` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |

#### Project archives

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `POST /api/project/export` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |
| `GET /api/file/download` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |
| `POST /api/project/import` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |

#### Framework HTTP behavior

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /static/<path>` | — | — | Crow framework static files; not part of the control API | X | — |

#### Filesystem and media

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/media/missing` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/media/locate` | — | — | API tokens may not reach it (filesystem / binary transfer); outside parity (D-02) | X | — |

#### Events

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `GET /api/events/plugins` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `GET /api/events/connections` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `PUT /api/events/connections` | — | — | API tokens may not change event connections (F-30); outside parity (D-02) | X | — |
| `POST /api/events/test` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `GET /api/events/jobs/<string>` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/events/options` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |
| `POST /api/events/discover` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON | T | v1 |

#### WebSocket commands

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `ws:play` | `/liveplay/cue/<cue>/play` | trigger | cue leaves | C | v1 |
| `ws:stop` | `/liveplay/cue/<cue>/stop` | trigger; keyed `,sf fade <s>` | cue leaves | C | v1 |
| `ws:pause` | `/liveplay/cue/<cue>/pause` | trigger | cue leaves | C | v1 |
| `ws:resume` | `/liveplay/cue/<cue>/resume` | trigger | cue leaves | C | v1 |
| `ws:seek` | `/liveplay/cue/<cue>/seek` | `,f` seconds | cue time leaves | C | v1 |
| `ws:stop_all` | `/liveplay/stop_all` | trigger; keyed `,sf fade <s>` | none | C | v1 |
| `ws:stop_current` | `/liveplay/stop_current` | trigger; keyed `,sf fade <s>` | none | C | v1 |
| `ws:go` | `/liveplay/go` | trigger | none | C | v1 |
| `ws:gain` | `/liveplay/cue/<cue>/gain` | `,f` dB (live, not saved) | none: write-only, nothing reports it | C | v1 |
| `ws:fade` | `/liveplay/api` | `,ss[s]` method path [json] | `/liveplay/reply/api` JSON; REST equivalent `POST /api/cues/<id>/fade` | T | v1 |
| `ws:set_next_item` | `/liveplay/cue/<cue>/arm`; `/liveplay/next/clear` | trigger | `/liveplay/next/*` | C | v1 |
| `ws:set_selection` | `/liveplay/cue/<cue>/select`; `/liveplay/selection/clear` | trigger | `/liveplay/selection/*` | C | v1 |
| `ws:select_step` | `/liveplay/select/{next,previous}`; `/liveplay/select/step` | trigger; `,i` delta | `/liveplay/selection/*` | C | v1 |
| `ws:set_show_mode` | `/liveplay/showmode` | `,i` 0/1 | same address | C | v1 |
| `ws:set_locale` | — | — | Per-WebSocket-connection state; no OSC meaning (display language of one window) | X | — |
| `ws:set_meter_hz` | `/liveplay/subscribe` rate argument | `,si` pattern hz | equivalent: per-subscription rate | C | v1 |
| `ws:set_analyser` | `/liveplay/subscribe ,s /liveplay/meter/bus/<bus>/spectrum` | `,s` | `,b` 2×96 float32 (big-endian) | D | later |
| `ws:bus_gain` | `/liveplay/bus/<bus>/gain` | `,f` dB | same address | C | v1 |
| `ws:bus_mute` | `/liveplay/bus/<bus>/mute`; `/mute/toggle` | `,i` 0/1; trigger | same address | C | v1 |
| `ws:bus_pfl` | `/liveplay/bus/<bus>/pfl`; `/pfl/toggle` | `,i` 0/1; trigger | same address | C | v1 |
| `ws:ping` | `/liveplay/ping` | any args | `/liveplay/pong` with the same args | C | v1 |
| `ws:set_view` | — | — | Per-WebSocket-connection state; no OSC meaning (which tab a window shows, for following) | X | — |

#### WebSocket server frames

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `frame:playback_snapshot` | — | — | Seeds the bridge state model on start and after reconnect | I | v1 |
| `frame:meters` | `/liveplay/meter/…`; cue `elapsed`/`remaining`/`progress` leaves and their `…/text` | — | meter class (explicit opt-in) and time class | C | v1 |
| `frame:cue_state` | `/liveplay/cue/<cue>/{transport,playing,paused}` | — | state class; also `/liveplay/notify/cue_state` | C | v1 |
| `frame:analyser` | `/liveplay/meter/bus/<bus>/spectrum` | — | `,b` blob | D | later |
| `frame:analyser_subscribed` | — | — | Acknowledgement consumed by the bridge | I | v1 |
| `frame:pong` | `/liveplay/pong` | — | echo of ping args | C | v1 |
| `frame:error` | `/liveplay/reply/<address>` | — | status error (D-19) | C | v1 |
| `frame:doc_patch` | `/liveplay/notify/<op>`; every op below | `,s` json | push to subscribers | N | v1 |

#### doc_patch operations

| Catalog entry | OSC address(es) | Args | Reply / feedback | Class | Release |
|---|---|---|---|---|---|
| `patch:project_changed` | `/liveplay/notify/<op>`; `/liveplay/project/*`, `/liveplay/cuelist/changed`; full resync of cue/cart/bus leaves | `,s` json | push to subscribers | N | v1 |
| `patch:project_migrated` | `/liveplay/notify/<op>` | `,s` json | push to subscribers | N | v1 |
| `patch:item_added` | `/liveplay/notify/<op>`; cue leaves; `/liveplay/cuelist/changed` | `,s` json | push to subscribers | N | v1 |
| `patch:item_updated` | `/liveplay/notify/<op>`; cue leaves | `,s` json | push to subscribers | N | v1 |
| `patch:item_removed` | `/liveplay/notify/<op>`; cue leaves; `/liveplay/cuelist/changed` | `,s` json | push to subscribers | N | v1 |
| `patch:items_reordered` | `/liveplay/notify/<op>`; cue numbers; `/liveplay/cuelist/changed` | `,s` json | push to subscribers | N | v1 |
| `patch:cart_slot_set` | `/liveplay/notify/<op>`; `/liveplay/cart/slot/<slot>/*` | `,s` json | push to subscribers | N | v1 |
| `patch:cart_slot_cleared` | `/liveplay/notify/<op>`; `/liveplay/cart/slot/<slot>/*` | `,s` json | push to subscribers | N | v1 |
| `patch:settings_patched` | `/liveplay/notify/<op>`; `/liveplay/project/setting/<key>` | `,s` json | push to subscribers | N | v1 |
| `patch:buses_patched` | `/liveplay/notify/<op>`; `/liveplay/bus/<bus>/*` | `,s` json | push to subscribers | N | v1 |
| `patch:outputs_changed` | `/liveplay/notify/<op>`; `/liveplay/bus/<bus>/output/*` of rewired buses | `,s` json | push to subscribers | N | v1 |
| `patch:bus_pfl_changed` | `/liveplay/notify/<op>`; `/liveplay/bus/<bus>/pfl` | `,s` json | push to subscribers | N | v1 |
| `patch:bus_pfl_cleared` | `/liveplay/notify/<op>`; `/liveplay/bus/<bus>/pfl` | `,s` json | push to subscribers | N | v1 |
| `patch:monitor_mono_changed` | `/liveplay/notify/<op>`; `/liveplay/preview/mono` | `,s` json | push to subscribers | N | v1 |
| `patch:preview_started` | `/liveplay/notify/<op>`; `/liveplay/preview/*` | `,s` json | push to subscribers | N | v1 |
| `patch:preview_stopped` | `/liveplay/notify/<op>`; `/liveplay/preview/*` | `,s` json | push to subscribers | N | v1 |
| `patch:master_gain_changed` | `/liveplay/notify/<op>`; `/liveplay/master/{gain,fader}` | `,s` json | push to subscribers | N | v1 |
| `patch:limiter_changed` | `/liveplay/notify/<op>`; `/liveplay/master/limiter` | `,s` json | push to subscribers | N | v1 |
| `patch:output_channel_gain_changed` | `/liveplay/notify/<op>`; `/liveplay/master/channel/<out>/trim` | `,s` json | push to subscribers | N | v1 |
| `patch:next_item_set` | `/liveplay/notify/<op>`; `/liveplay/next/*`, `/liveplay/cue/<cue>/armed` | `,s` json | push to subscribers | N | v1 |
| `patch:selection_changed` | `/liveplay/notify/<op>`; `/liveplay/selection/*`, `/liveplay/cue/<cue>/selected` | `,s` json | push to subscribers | N | v1 |
| `patch:show_mode_changed` | `/liveplay/notify/<op>`; `/liveplay/showmode` | `,s` json | push to subscribers | N | v1 |
| `patch:locale_changed` | `/liveplay/notify/<op>`; `/liveplay/locale` | `,s` json | push to subscribers | N | v1 |
| `patch:meter_hz_changed` | — | — | Per-WebSocket-connection state; no OSC meaning (meter-rate acknowledgement) | X | — |
| `patch:prefs_changed` | — | — | API tokens may not reach it (belongs to a person); outside parity (D-02) (sent only to that person's sockets) | X | — |
| `patch:waveform_ready` | `/liveplay/notify/<op>` | `,s` json | push to subscribers | N | v1 |
| `patch:waveform_failed` | `/liveplay/notify/<op>` | `,s` json | push to subscribers | N | v1 |
| `patch:advance_pending` | `/liveplay/notify/<op>`; `/liveplay/advance/{pending,from,due}` | `,s` json | push to subscribers | N | v1 |
| `patch:event_fired` | `/liveplay/notify/<op>` | `,s` json | push to subscribers | N | v1 |
| `patch:event_connections_changed` | `/liveplay/notify/<op>` | `,s` json | push to subscribers | N | v1 |
| `patch:tabs_changed` | `/liveplay/notify/<op>`; `/liveplay/tabs/changed` | `,s` json | push to subscribers | N | v1 |
| `patch:cart_keys_changed` | `/liveplay/notify/<op>` | `,s` json | push to subscribers | N | v1 |
| `patch:client_views` | — | — | Per-WebSocket-connection state; no OSC meaning (operators following windows) | X | — |
| `patch:client_view_id` | — | — | Per-WebSocket-connection state; no OSC meaning | X | — |

## 6. Work packages

Order matters: each WP assumes the previous ones. **Core** marks a WP that changes LivePlay itself (isolate it in
its own commit/PR).

### WP0: Parity contract and check (docs + scripts only)

- **Scope:** `osc.json` (from `_gen-parity-matrix.mjs`'s map, expanded to one `addresses[]` entry per curated
  address in §5.3 and the overview's map, including every DSP leaf), `check-osc-map.mjs` (§5.2) and its
  teeth-checks, `docs/README.md` row. No CI job yet: it moves to WP12 (D-32).
- **Accept:** `check-api-reference.mjs`, `check-osc-map.mjs` and `check-osc-map.test.mjs` pass locally; the
  teeth-checks fail as described.
- **Tests:** `check-osc-map.test.mjs` (every rule).
- **Status:** done 2026-12-01: 207 catalog entries, 192 addresses (328 with mirrored forms), 20 teeth-checks.
  Contract refinements found while building it are D-31.

### WP1: OSC core library

- **Scope:** `liveplay/osc/` codec (all 1.0/1.1 types, bundles, nested bundles, timetags parsed but executed
  immediately), framers (SLIP double-END with ESC handling; int32 length prefix with a max packet size of 64 KiB;
  first-byte detector), pattern matcher (§3.3). Re-point `events/osc.hpp` at it.
- **Accept:** event-plugin e2e (`server/tests/e2e/events-e2e.js`, `xair` suites where hardware allows) unchanged;
  unit suites pass under MSVC ASan; decoding never reads past the buffer.
- **Tests:** `osc_codec_test` (round trip per type; spec examples from OSC 1.0; malformed corpus: truncated
  string, missing padding, blob size past end, unknown type tag → discard, missing type tag string → accept as
  no-args), `osc_framing_test` (SLIP with END/ESC in payload, partial reads, back-to-back packets, garbage
  between frames; length prefix split across reads; oversize → close), `osc_pattern_test` (the OSC 1.0 rule
  table, `[!a-c]`, `{a,b}`, `//` at start/middle, no match across `/`), a 100 000-packet mutation test.
- **Status:** done 2026-12-01. `liveplay-osc-core` (`codec`, `framing`, `pattern`) is built, `events/osc.hpp`
  forwards to it, and `events/osc.cpp` is removed. The four suites (80 + 34 + 100 + 5 checks) pass, with no
  warnings, under:
  - MSVC with ASan;
  - GCC 15.2 with ASan + UBSan in WSL.

  All 11 planted bugs were caught. The MSVC server build is clean, and `events-e2e.js` passes against it.
  `xair-e2e.js` was not run because no mixer was connected.

  Two choices were made while building it:
  - TCP also accepts SLIP without the leading END (first byte `/` or `#`).
  - A SLIP frame over 64 KiB is dropped rather than closing the connection (SLIP can resync; a length prefix
    can't).

  Not verified: macOS (Clang).

### WP2 (Core): Service-plugin framework

- **Scope:** `plugins/service.hpp` interfaces, `plugins/registry.cpp`, start/stop in `main.cpp`, a no-op test
  plugin behind a build flag.
- **Accept:** server starts and stops cleanly with zero and one plugin; a plugin throwing in `start()` is logged
  and disabled, the server keeps running.
- **Tests:** unit test of the registry; `stability-e2e.js` still passes.
- **Status:** done 2026-12-01. What was built:
  - `plugins/service.hpp` (§4), `plugins/registry.hpp` + `registry.cpp`, start/stop in `main.cpp`.
  - The test plugin (`test_service.cpp`, CMake option `LIVEPLAY_TEST_SERVICE_PLUGIN`, off by default). It is a
    worker thread and nothing else. `LIVEPLAY_TEST_SERVICE=throw-create|throw-start|throw-stop` makes it fail on
    purpose.

  Test results:
  - `service_registry_test` (70 checks) passes under MSVC `/W4` with no warnings, and under GCC 15.2 in WSL with
    ASan+UBSan and with TSan. The one TSan-build warning is pre-existing, in `logger.cpp`.
  - All 13 planted bugs were caught. The first run missed one: a `stop()` that detached its thread instead of
    joining it. The test plugin's thread now logs "finished" as its last act, after a short wind-down, and the
    tests require that line before "joined".
  - `service-plugins-e2e.js` (34 checks: zero plugins, one plugin, and a throw in create/start/stop) passes on
    Windows. A planted bug (plugins stopped after the control server) turned two of its checks red.
  - `stability-e2e.js` passes against both builds; `events-e2e.js` passes against the test-plugin build.

  Until WP3, `main.cpp` hands plugins an `UnavailableApiClient`: every call answers status 0 with "not
  available", and `auth_required()` is the user store's. WP3 replaces it with `api_client_local.cpp`.

  Settings are `{}` until WP4 wires `ServerConfig`'s `osc` object into `start_all`'s settings source and
  `apply_config`.

  Not verified: macOS (Clang), and the e2e on Linux.

### WP3 (Core): ApiClient, virtual sessions, service principal

- **Scope:** `api_client_local.cpp` (cpp-httplib to `127.0.0.1:<port>`, 2 s timeout); `ControlServer` virtual
  sessions fed from `broadcast_loop` and `broadcast_doc_patch` with the same masking (`is_api` copy) and
  `authorize` re-checks, `playback_snapshot` on registration; `handle_ws_message` callable with a remote-IP string
  instead of a socket; `UserStore` in-memory service principal (API-token kind, name "OSC", never written to
  `users.json`, never listed by `/api/tokens`).
- **Accept:** a test plugin receives the same frame sequence a real WS client receives during a scripted cue run;
  with login on, its requests succeed as an API token and are refused on admin/fs routes; secrets in a
  `doc_patch` arrive masked; no new lock is taken under `ws_mutex` (the callback enqueues).
- **Tests:** new e2e `osc-apiclient-e2e.js` (compare frames with a WS client side by side); `auth-e2e.js`,
  `credentials-e2e.js`, `client-session-e2e.js` still pass. Teeth: drop the masking for virtual sessions and see
  the credential assertion fail.
- **Status:** done 2026-12-01. What was built:
  - `UserStore::issue_service_token`: an API token held in memory only. It is never in `users.json`, an export or
    `/api/tokens`, can't be renamed or revoked, survives an import, and has an id (`service-…`) that no stored
    or imported token can have.
  - `ControlServer` virtual sessions (`add_virtual_session` / `remove_virtual_session`), fed by every fan-out
    that feeds a socket: the broadcast loop, `broadcast_doc_patch`, `broadcast_event_connections`, and the
    default-locale frame. They get the API-token masking (D-33) and the same credential re-check.
    `broadcast_to_user` skips them.
  - `ControlServer::run_command`: `handle_ws_message` now takes a peer name instead of the socket.
  - `net/api_client_local.hpp/.cpp` (`LocalApiClient`), and `main.cpp` hands it to the plugins in place of
    WP2's stub. It is built only when the build has a service plugin, so a release build issues no credential
    and logs nothing new.
  - The test plugin records its frames and runs API calls a test hands it through a folder
    (`LIVEPLAY_TEST_SERVICE_DIR`).

  Test results:
  - `osc-apiclient-e2e.js` (53 checks) passes on Windows, in all six runs. Through a scripted cue run (play,
    an arm from the plugin, GO, a stop from the socket, Stop All, a natural end), the plugin's 80 frames equal
    the socket's frame for frame.
  - `service_principal_test` (32 checks) passes under MSVC `/W4` (25 runs) and under GCC 15.2 in WSL with
    ASan+UBSan and with TSan.
  - Planted bugs: 12 of 12 caught by the e2e, including the guide's own (virtual sessions sent the unmasked
    `doc_patch`); 5 of 5 by the principal test; 2 of 2 by the new registry checks. WP2's 13 still all caught.
  - `auth-e2e.js` (111 checks), `credentials-e2e.js` (50), `client-session-e2e.js` (21), `stability-e2e.js`
    (both builds), `events-e2e.js` (23), `service-plugins-e2e.js` and CTest (20 suites) all pass. (Counts
    corrected in WP4: the first result line of each log carried a byte-order mark, and a count anchored at
    the line start missed it.)

  Found and fixed on the way:
  - The registry change in §4: `stop_all()` could be held off by callers for up to 55 s.
  - "No new lock under `ws_mutex`": the only lock a virtual session adds there is the plugin's own queue lock,
    a leaf. The `UserStore` lock its re-check takes is the one sockets already take there.

  Left for later WPs:
  - The 2 s timeout is the guide's; a long request (loading a big show) can outlast it. WP6 should decide
    per route.
  - Not verified: macOS (Clang), and the e2e suites on Linux.

### WP4 (Core): Configuration and status

- **Scope:** `ServerConfig` structured kind and live-apply for `osc` (schema in §7); validation (ports 1..65535,
  CIDRs, rates, unique destination names); `--lock-server-config` honoured; `GET /api/osc/status` (admin: clients,
  subscriptions, counters) catalogued in `reference.json` and classified `excluded` (admin) in `osc.json`.
- **Accept:** PATCH applies without restart and `apply_config` sees it; invalid input is refused with the field
  named; lock refuses writes.
- **Tests:** extend `server-config-e2e.js` and `settings-registry-e2e.js`.
- **Status:** done 2026-12-02. What was built (choices for review: D-34):
  - `ServerConfig`: `osc` as a structured setting. New kinds (object, list, choice, ipAddress, cidr, host,
    oscPatterns) are described by the same `Field` list, so the file reader, `--help`, GET and PATCH still
    share one schema. Addresses are parsed strictly and stored canonical; the rules are in §7.
  - `GET /api/server/config` lists `osc` under a new `objects` array, with each member's range, default and
    help. The PATCH response gains `appliedLive` and `notAppliedLive`.
  - Live apply: `ControlServer::set_service_plugins`. A PATCH that writes `osc` hands the plugin its settings
    at once, under a lock, so two patches reach it in the order they were written. `main.cpp`'s settings
    source (stored over defaults, an empty `bind` made the server's own) feeds `start_all` as well.
  - `GET /api/osc/status` (admin, in `access_for`), catalogued in `reference.json` (schemas `OscSettings`,
    `OscStatus`) and `excluded` in `osc.json`.
  - At boot, each bad `osc` member in `liveplay.json` is warned about by its path, and the server starts.
  - The test plugin takes `LIVEPLAY_TEST_SERVICE_ID` (to play `osc`) and `LIVEPLAY_TEST_SERVICE=throw-apply`.

  Test results:
  - `server_config_test` (141 checks, new) passes under MSVC `/W4`, and under GCC 15.2 in WSL with ASan+UBSan
    and with TSan. 15 of 15 planted bugs caught.
  - `server-config-e2e.js` passes: 78 checks on a build without service plugins, 86 with the test plugin
    playing `osc`. 11 of 11 planted bugs (in `control_server.cpp` and `main.cpp`) caught.
  - `settings-registry-e2e.js` (38 checks) shows that `osc` sent as a project setting never reaches a show.
  - The three Node checks, CTest (21 suites), `auth-e2e.js` (111), `service-plugins-e2e.js` (34),
    `osc-apiclient-e2e.js` (53) and `stability-e2e.js` (19, both builds) pass.
  - Every changed server file compiles under GCC 15.2 (`-fsyntax-only`, the server's own warning flags) with
    no new warning. GCC first found 75 `-Wmissing-field-initializers` in the new schema; `Field`'s text
    members now have defaults.

  Found on the way:
  - The WP3 e2e counts above were one short each (now corrected).
  - Not fixed, outside this WP: GCC warns about `main.cpp`'s `--help` (`%zu` given an `unsigned long long`)
    and two unused colour helpers. Harmless; they predate the OSC work.

  Left for later WPs:
  - WP5: once the real plugin has the id `osc`, the test plugin can't also take it (the registry refuses a
    duplicate id). Decide then whether the plugin half of `server-config-e2e.js` drives the real plugin.
  - WP5: `osc.port` equal to the server's own port (or 4481) is not refused; a bind failure belongs in
    `status()`. WP5 and WP8 define `status` and document it in `reference.json` (its example is `{}`).
  - WP11: the OSC pane renders from `objects[]` (key `osc`) and its `members`.
  - Not verified: macOS (Clang), and the e2e suites on Linux.

### WP4b (Core): API additions: live send route and bus numbers

- **Scope:**
  1. `POST /api/buses/<id>/send {id, levelDb}`: live and unsaved, like `/api/buses/<id>/pan`, applied through the
     same engine path `Host::set_bus_live` uses for `"send"`; 404 for an unknown bus or send.
  2. Bus `number` (D-26): integer ≥ 1 on every bus that holds neither role, saved in the project document,
     unique within the show. On creation: the lowest unused number. On load of a show without numbers: assign in
     mixer `order`. `PATCH /api/buses/<id> {number}` renumbers (409 on a clash). `GET /api/buses` and
     `summary.buses[]` include it; `buses_patched` carries it.
  3. Desktop: show the number on each strip and allow renumbering (exact placement is a UI decision for this WP).
  4. `reference.json`: the new route (and `check-api-reference.mjs` passes), `Bus.number` in the schema;
     `osc.json`: classify the new route as `internal` (live path of the send leaves) and add `…/number`.
- **May touch (this WP only):** `server/src/core/project_state.cpp` / `.hpp` (bus model, numbering, migration),
  `server/src/net/control_server.cpp` (the route), `client/app/components/MixerStrip.vue` and the mixer types,
  `client/locales/*.json`, `docs-site/public/api/reference.json`.
- **Accept:** a send moves audibly while the OSC fader moves and is saved once at rest; numbers survive save,
  reload and mixer reorder; deleting bus 2 then creating a bus gives it 2; a 2.6 show opens with numbers in mixer
  order; LivePlay 2.6 opens a 2.7 show (ignoring `number`).
- **Tests:** extend `sends-e2e.js` (live send audible, not saved), `roles-e2e.js` (role moves don't change
  numbers; `master` resolves to the role holder), `migration-e2e.js` (numbering on load).
- **Status:** done 2026-12-05. What was built (choices for review: D-35):
  - `POST /api/buses/<id>/send {id, levelDb}` calls `ProjectState::set_bus_send_live`, the path
    `Host::set_bus_live("send")` already used. It writes nothing to the document and broadcasts nothing. An unknown
    bus, or a send the bus doesn't have, is 404. A body without `id` or a numeric `levelDb` is 400: a missing level
    is not read as unity.
  - `BusDef::number` (0 = none; 1..`kMaxBusNumber` = 999):
    - On load, `number_buses_locked` runs once the roles are settled and the list is in mixer order. It drops
      duplicates (the first bus in mixer order keeps the number), then gives each bus that holds no role and has no
      number the lowest free one. This is not counted as a migration.
    - `create_bus` gives the lowest free number.
    - `PATCH {number}` renumbers. Anything but a whole number 1..999 is 400. A number another bus has is 409
      ("bus number 3 is taken by 'Drums'"), checked under the lock before anything moves and again after the lock
      is retaken.
    - A holder that hands on its role with no number gets the lowest free one. Every other number stays as it is.
    - The number is written to the file only when set. `GET /api/buses`, `GET /api/buses/<id>`, `summary.buses[]`
      and `buses_patched` carry it (`null` for none).
  - Desktop:
    - The number sits at the left of the strip header.
    - Double-clicking it, or Renumber in the strip menu, opens a number field. Enter or leaving the field commits;
      Esc cancels. The bus is patched, then the show is saved.
    - A refusal turns the number amber, with the server's reason as its tooltip, for 6 s. Nothing is saved.
    - Role holders without a number show none and have no Renumber. The channel view has no Renumber.
    - Four new strings in all 21 locales.
  - `reference.json`: the new route, `Bus.number`, the PATCH errors, the bus examples, `StateSummary` and the
    `buses_patched` notes. `osc.json`: the route is `internal` and covers the send `level`/`fader` leaves, and the
    `…/number` doc states the rules.

  Test results:
  - `roles-e2e.js` (95 checks, 25 new), `sends-e2e.js` (45, 12 new) and `migration-e2e.js` (70, 13 new) pass. The
    live send at -12 dB is measured 12.0 dB down and is neither saved nor broadcast. The settled PATCH lands with
    no jump in level.
  - LivePlay 2.6.0's server (the installed one, scratch port and data) opens a 2.7 show with every bus, name,
    order, role, output and send intact, ignores `number` and reports no migration (8 checks).
  - The client test (`mixer-regression-tests.js`) runs `MixerStrip.vue`'s own script:
    - a free number is patched, then saved;
    - a refused number saves nothing and shows the server's reason;
    - the same number, or an empty field, sends nothing;
    - a role holder without a number opens nothing.
  - A headless browser on the built client against a scratch server (15 checks):
    - numbers 1, 2, 107 (on a mono strip) and 999 fit without overflow;
    - the double-click, the menu entry, Esc and a refusal naming the other bus all work;
    - no console errors.
  - `nuxt generate`, `check-api-reference.mjs`, `check-osc-map.mjs` (209 entries) and its test pass.
  - 20 of 20 planted bugs caught: 16 in `project_state.cpp` and `control_server.cpp` (each rebuilt and run
    against the suites named for it), 4 in `MixerStrip.vue`'s renumbering, caught by the client test.
  - The six server files that see `project_state.hpp` compile under GCC 15.2 in WSL (`-fsyntax-only`, the
    server's own warning flags) with no warning that HEAD doesn't already have. MSVC builds both trees with
    none; CTest (21 suites) passes.
  - Unchanged and passing:
    - `busbus-e2e.js` (27), `pfl-e2e.js` (49), `liveplay-plugin-e2e.js` (24, its send fades take the same engine
      path), `preview-sends-e2e.js`, `materialise-skip.js` (6) and `audit-fixes-e2e.js` (51);
    - `settings-registry-e2e.js` (38), `server-config-e2e.js` (78 plain, 86 with the test plugin) and
      `stability-e2e.js` (19).

  Found on the way:
  - A show saved by LivePlay 2.6 loses the numbers: 2.6 drops keys it doesn't know. On the next load 2.7 numbers
    it again in mixer order. Nothing 2.7 can do; worth a line in the 2.7 notes (WP12).
  - `sourceLine` in `reference.json` is stale for most routes and nothing checks it. The new route has its real
    line.
  - Touched beyond this WP's list:
    - `BusMenu.vue`, the strip menu that the overview's open question named;
    - `client/tests/mixer-regression-tests.js`, for the client test;
    - the e2e README.
  - The §5.3 matrix was not regenerated (it may lag, as after WP4).

  Left for later WPs:
  - WP9: the "saved once at rest" half of the acceptance is the OSC side's settle PATCH (D-15). This WP gives it
    the route and shows the settled PATCH lands without a jump.
  - WP6/WP7: `<bus>` resolves through `number` in `GET /api/buses`; `master`/`preview` through the role flags.
  - Not verified: macOS (Clang), and the e2e suites on Linux.

### WP5: Network layer

- **Scope:** UDP socket and TCP acceptor on the configured bind/port; framing detection; client table keyed by
  `ip:port` (UDP) or connection (TCP); allow-list with roles; leases; `/liveplay/replyPort`; caps; `/liveplay/ping`,
  `/version`, `/connect`, `/disconnect`; rebind on config change; default **off**.
- **Accept:** disabled = no socket bound (verify with a bind attempt); non-allowed source gets no reply; lease
  expiry after `leaseSeconds`; TCP SLIP and length-prefix both work on the same port.
- **Tests:** `osc-net-e2e.js`; unit test of the lease clock with an injected clock.
- **Status:** done 2026-12-05. What was built (choices for review: D-36):
  - The OSC service plugin, `make_osc_service_plugin()`, id `osc`, in every build's builtin list, off until turned
    on. In a `-DLIVEPLAY_TEST_SERVICE_PLUGIN=ON` build the test plugin comes second, and when it plays `osc`
    (`LIVEPLAY_TEST_SERVICE_ID=osc`) the real one is left out, since two plugins can't share an id.
  - `src/plugins/osc/` (target `liveplay-osc-plugin`):
    - `settings`: the settings as handed over, parsed again with every member named on a refusal; allow-list
      networks and admission (the most specific entry decides; an empty list is this computer, with control).
    - `clients`: the client table, without sockets: UDP clients by source `ip:port`, TCP by connection; the
      cap; leases on a clock the caller passes; roles; the error budget (20 at once, 20 a second).
    - `net`: one I/O thread (asio). The UDP socket and the TCP acceptor on `bind:port`; TCP framing detected
      per connection, replies in it; rebind on a change; a port that can't be bound reported in `status` and
      tried every 5 s (and on any save); the lease sweep every 500 ms.
    - `lanes`: each client's messages in order, four clients at a time, 1024 waiting at most per client.
    - `dispatch`: `/liveplay/ping`, `/version`, `/connect`, `/disconnect`, `/replyPort`; every other address is
      an error until WP6. Replies and errors on `/liveplay/reply/…` (§3.4), a UDP answer over 8 KiB refused.
    - `plugin`: start, live apply (reopening only the transport whose address changed), `status`.
  - `status` is `{udp, tcp, clients, counters}`, documented in `reference.json` (`OscPluginStatus`,
    `OscClient`, `OscCounters`) with a real example.
  - Nothing is logged of a token or of `/liveplay/connect`'s argument; refusals are logged once a minute per
    source.
  - WP4's open items: the test plugin standing in as `osc` now leaves the real one out, and
    `server-config-e2e.js` drives the real plugin in a release build. A bind failure is in `status`; `osc.port`
    is still not refused on save (D-36). LivePlay's HTTP port fails for TCP and works for UDP (tested). The
    discovery port, 4481, was not tried, to leave the installed LivePlay's discovery alone.

  Test results:
  - `osc_clients_test` (54 checks: networks, admission, the cap, the lease on an injected clock, allow-list
    changes, the error budget, settings) and `osc_lanes_test` (13) pass under MSVC `/W4`, and under GCC 15.2 in
    WSL with ASan+UBSan and with TSan. CTest: 23 suites.
  - `osc-net-e2e.js` (103 checks, new) passes against a release build: every accept criterion, plus TCP split
    packets, bundles, IPv6 on `::1`, the HTTP port, the login and a revoked token. It runs the server with
    `--verbose`, so the token check reads the per-message debug line too.
  - `lib/osc.js`'s command line, tried against a scratch server: a pong for each type sent, the version, an
    error reply.
  - On Linux (GCC 15.2, WSL), a scratch harness (not in the repo: the full server needs libraries this WSL
    lacks) drives the real plugin over loopback sockets with a stub `ApiClient`. 34 checks pass under ASan+UBSan
    and under TSan: off binds nothing; UDP and TCP (SLIP and length prefix) on one port; replyPort; the lease;
    a move to another port and back, the old port's 3 `TIME_WAIT`s in the way (`SO_REUSEADDR`); a taken port
    and its retry; `::1`; the allow-list and roles; the login; off and on; stop with clients on both transports.
    `osc_lanes_test` ran 20 times clean under each sanitizer.
  - 24 of 24 planted bugs caught, each by the check written for it: 14 by `osc-net-e2e.js` alone, 6 by it and
    `osc_clients_test`, 1 by `osc_clients_test` alone, 3 by `osc_lanes_test`. A runner put each in, rebuilt,
    ran the suites, required the named checks to fail, and restored by writing (sources byte-identical after).
  - `server-config-e2e.js` now drives the real plugin in a release build (85 checks: it listens where each change
    says, and a new lease reaches a client it pings) and the test plugin in the other (86).
    `service-plugins-e2e.js` (38) checks the release build starts the OSC plugin alone, off.
  - Unchanged and passing: `osc-apiclient-e2e.js` (53), `stability-e2e.js` (19, both builds), `events-e2e.js`
    (24), `auth-e2e.js` (111), `credentials-e2e.js` (50), `settings-registry-e2e.js` (39), the three Node checks
    (the isolation scan now covers the plugin's 15 files).
  - Every new plugin file compiles under GCC 15.2 with the server's warning flags and no warning;
    `registry.cpp` has none HEAD doesn't.

  Found on the way:
  - §3.4 and the overview said replies go to `/liveplay/reply/<original address>`, and the overview's example
    showed `/liveplay/reply/liveplay/cue/*/play`, while every entry in the map answers `/liveplay/x` on
    `/liveplay/reply/x`. The code follows the map; both texts and the example now say so.
  - A release build now always builds the `LocalApiClient` and issues the in-memory service token at start,
    OSC on or off (WP3's behaviour once a plugin exists).
  - TSan (GCC, WSL) found a race in `osc_lanes_test` itself: a `Gate` on the stack was destroyed while a lane
    thread was still inside its `release()`. Each pool is now declared after what its jobs use, so it is joined
    first. MSVC has no TSan; the lanes themselves were clean.
  - The Linux harness showed a TCP client that the allow-list removed, closing at the same moment, logged as
    "a TCP client" without its address. Each session now keeps its label.
  - A planted bug (replies always in SLIP) showed the e2e's own length-prefix reader looping on a SLIP stream
    (an END read as a negative length) until Node ran out of memory, leaving its server running. It now stops
    at an impossible length and says so, and the check fails as it should.
  - Another (turning OSC off without closing its TCP connections) hung the server: the I/O thread still had
    reads pending, so `Net::stop()`'s join never returned and the PATCH that turned OSC off never answered.
    `Net::stop()` now ends with `io_.stop()`, so neither turning OSC off nor quitting can wait on a pending
    handler; the e2e's requests have a time limit; and the log says each connection was closed.
  - Touched beyond this WP's list: `server-config-e2e.js` and the e2e README (both now in §2's table), and WP2's
    `service-plugins-e2e.js`, since the real plugin is in every build.

  Left for later WPs:
  - WP6: the address map replaces "LivePlay has no OSC address …"; `/liveplay/alwaysReply`; the `read` role
    refusing writes.
  - WP8: per-client byte budgets replace the 1 MiB TCP send cap; `maxPatternsPerClient` and
    `clientBytesPerSecond` are parsed and not yet used.
  - WP12: macOS's `SO_REUSEADDR` (open item in the overview); whether to refuse `osc.port` equal to the
    server's port or 4481 on save; `SO_EXCLUSIVEADDRUSE` on Windows (for review).
  - Not verified: macOS (Clang), and the e2e suites on Linux (the harness above stands in for the network part).

### WP6: Address map, dispatcher, tunnel

- **Scope:** embedded `osc.json`, handler registry, `<cue>` resolution, trigger rule, keyed args, coercion,
  patterns with single-target refusal, error replies and rate limit, `alwaysReply`, tunnel with deny-list, all
  **command** handlers (transport, cue, cart, master, preview, project, system). Ordered per-client lanes on a
  pool of 4 threads (a blocking play, which waits for decode, delays only that client).
- **Accept:** every curated command address in `osc.json` does what its `covers` routes do (parity e2e); refusals
  as specified.
- **Tests:** `osc_address_test`, `osc_coerce_test` (unit); `osc-commands-e2e.js`; `osc-parity-e2e.js` walks
  `osc.json` and exercises every curated command and every tunnel entry against a scratch show built with
  `PUT /api/project/document`.
- **Status:** done 2026-12-06. What was built (the user's decisions, and the choices for review: D-37):
  - `src/plugins/osc/`, new:
    - `address_map`: `osc.json`, compiled in (CMake writes it into `generated/osc_map_data.cpp`, and editing the
      file reconfigures) and parsed once: lookups with placeholders and mirrored forms, the catalog's routes, and
      which addresses a pattern could reach.
    - `args`: the trigger rule, keyed parameters and coercion (§3.2).
    - `space`: the show as one message sees it, each part read at most once: cue numbers from
      `indexDisplayStart`, `selected`/`next`/`current`, carts and their pages, buses by role, number and id, and a
      pattern's concrete targets.
    - `handlers` (the table, checked against `osc.json`; the API's answers as outcomes; fades) and
      `handlers_transport`, `_cue`, `_cart`, `_master` (with Preview), `_bus` and `_project`: a handler for every
      command address (78 with their forms). `handlers_later`: what WP7, WP8 and WP10 will answer, and what only
      LivePlay sends.
    - `tunnel`: `/liveplay/api` and its deny-list (§3.5).
  - `dispatch` now resolves every address: a literal or a pattern (D-12); the role and login checks; the handler,
    run as the client (its API token, with the login on); the reply, `ok` only after `/liveplay/alwaysReply`. The
    plugin refuses to start if `osc.json` and the build's handlers disagree.
  - `ApiClient::request` takes a time limit for one call (D-37). `LocalApiClient` says the limit in its error,
    and doesn't reuse a connection that gave up.
  - `osc.json`: `cart.stop` and `cart.stop_cut` also cover the cue's stop route, which they use with a fade or a
    cut.

  Where the build differs from this guide:
  - §2's layout named `handlers_dsp` and `handlers_system`: the DSP addresses are leaves (WP7), and
    `/liveplay/version` stayed in `dispatch`. `args`, `space`, `tunnel` and `handlers_later` are new. The layout
    now says so.
  - §3.2's table takes nothing after a value address's value, but `osc.json` gives `/liveplay/select/step` a keyed
    `scope`, so a value address takes keyed pairs after its value where the map names them.
  - §3.4 and §3.5 show `status` as `ok` or `error`. A refusal by role or login, and the API's own 401 or 403 (the
    tunnel's included), is `denied`, as WP5's `/liveplay/connect` already answered.
  - A `/liveplay/reply/…` sent to LivePlay is dropped, not refused (D-37). The other addresses only LivePlay sends
    are refused.
  - Touched beyond this WP's list: `docs-site/scripts/check-api-reference.mjs` (now in §2's table). It read the
    plugin's `{"type", "set_next_item"}` as a frame the server emits. Inside `server/src/plugins/` such a literal
    is now a command the plugin sends, and must be one the server takes (both checked with a planted source).

  Test results:
  - `osc_address_test` (116 checks, new: the map against its handlers, `could_match` against the pattern matcher,
    the show's numbering, every command's request through a fake API, the tunnel's deny-list against the rules
    read from `control_server.cpp`) and `osc_coerce_test` (40, new) pass under MSVC `/W4`, every plugin file
    recompiled with no warning. CTest: 25 suites.
  - `osc-commands-e2e.js` (83 checks, new) and `osc-parity-e2e.js` (136, new: the 78 command forms each against
    its covers, from the same state; 47 tunnel and internal routes against REST; every excluded HTTP route
    refused without a request) pass against a release build.
  - `osc-apiclient-e2e.js` (56: three new checks that a call's own limit holds, says so, and leaves the pool
    usable), `osc-net-e2e.js` (103), `service-plugins-e2e.js` (38), `server-config-e2e.js` (85 on the release
    build, 86 on the test-plugin build) and `stability-e2e.js` (19, both builds) pass. The Node checks pass:
    `check-osc-map.mjs` (its isolation scan covers the OSC library's and plugin's 37 files), its 20 teeth, and
    `check-api-reference.mjs`.
  - 49 of 49 planted bugs caught, each by the check written for it: 17 by `osc_address_test` alone, 14 by
    `osc-commands-e2e.js` alone, 5 by `osc_coerce_test` alone, 8 by the address test and the commands e2e, 2 by
    the address test and the parity e2e, 2 by all three, 1 by the coerce test and the commands e2e. The first run
    caught 45. Of the four it missed, one was the runner's expectation (the bug was caught, by other checks), and
    three were gaps, now closed: nothing checked that the tunnel answers with `alwaysReply` off, that the API's
    401 and 403 through the tunnel are `denied`, or that a value address's 0 still runs (`seek 0` would have
    been ignored as a button's release). Sources byte-identical after.
  - On Linux (GCC 15.2, WSL), `osc_address_test`, `osc_coerce_test`, `osc_clients_test` and the service-registry
    suite pass under ASan+UBSan and under TSan, and every plugin file WP6 added or changed, and
    `test_service.cpp`, compiles with the server's warning flags and no warning (`api_client_local.cpp` was
    built by MSVC only). The WP5 scratch harness, extended (not in the repo), drives GO, a release, a
    pattern, D-12 and the tunnel through the real plugin with a stub `ApiClient`, then four clients at once
    sending 80 messages each without waiting, on all four lanes: 43 checks pass under both sanitizers.

  Found on the way:
  - Crow logs `[ERROR] … buffer write error` when a client hangs up before its answer is written, which the 1 ms
    check does on purpose. `osc-apiclient-e2e.js`'s "no error was logged" now allows that one line.
  - Buses survive `PUT /api/project/document`, so the parity suite reuses its bus rather than adding one per
    reset. Its refused-route probes ran into the 20-a-second error budget and are paced at 70 ms.
  - `/api/events/test` answers within 50 ms, so the limit check waits on `waveform_path` over a 5-minute WAV.
  - In the harness's burst (324 datagrams at once, the I/O thread slowed by a sanitizer), Linux dropped 13 to 90
    of them for a full receive buffer before the plugin read them: its UDP socket has the OS default (212,992
    bytes in this WSL). Every datagram the plugin read was answered, and its own counters show no loss.
  - GCC 15.2 warns `-Wmaybe-uninitialized` inside libstdc++'s `<regex>` (which `address_map` uses for the map's
    placeholder patterns), but only with a sanitizer on: a five-line file using `std::regex` gets the same
    warnings, and `address_map.cpp` built with the server's flags at `-O2` or `-O3` gets none. GCC's TSan
    builds also warn that `atomic_thread_fence` isn't supported (`-Wtsan`, from asio, the logger and the codec),
    as before WP6.

  Left for later WPs:
  - WP7: every leaf, read or written, and the eight queries (until then an error naming WP7). Preview's mono
    toggle reads the summary, then sets the opposite, so two clients toggling at the same moment can both set the
    same value; the route takes a state, not a toggle.
  - WP8: subscriptions (an error naming WP8 until then); `maxPatternsPerClient`; whether the UDP socket should
    ask for a larger receive buffer (`SO_RCVBUF`) than the OS default, beside the per-client budgets. WP10:
    meters.
  - Not verified: macOS (Clang), and the e2e suites on Linux (the WSL harness stands in for them).

### WP7: State model and reads

- **Scope:** frames → leaf values for cues, carts, buses (incl. DSP leaves and sends), master, preview,
  selection, next (derived), advance, project, settings, showmode, locale; time leaves; `/liveplay/state`,
  `/cuelist`, `/buses`, `/cart/pages`, `/tabs`, `/engine/stats`; `/liveplay/notify/<op>`.
- **Accept:** every readable leaf returns the same value the REST API reports at that moment (parity e2e reads
  each one and compares with REST).
- **Tests:** extend `osc-parity-e2e.js`; unit tests of the derived `current`/`next` rules against summaries.
- **Status:** done 2026-12-06. What was built (the user's decisions, and the choices for review: D-38):
  - `src/plugins/osc/`, new:
    - `state`: the state model. The virtual session's frames are queued as they come (a meters frame only keeps
      the newest) and applied by a thread, or by the next read, whichever comes first. It keeps the show's
      document (the playlist with its groups, the header and its settings, the cart-only items), read again after
      a frame that changes it, the session's `playback_snapshot`, more than 4096 frames waiting at once, or 5 s.
      It also keeps the sequencer's wait (`advance_pending`), and makes `/liveplay/notify/<op>`,
      `/liveplay/cuelist/changed` and `/liveplay/tabs/changed` for WP8 to send.
    - `values`: cue numbers, the trimmed length, time text, dB and the fader's travel.
    - `handlers_query`: the eight queries.
  - Every leaf has its handler: `handlers_transport` (Show Mode, the locale, the selection, Up Next, the wait),
    `_cue` (a cue's and a cart's leaves), `_master` (gain, fader, limiter, each output's trim, Preview),
    `_project` (name, open, loading, version, progress, the show settings) and `_bus` (fields, sends, DSP). A leaf
    with no argument reads; with one it writes, then reads again and answers on its own address whatever
    `alwaysReply` says. Continuous leaves are read; a write to one is an error naming WP9. `handlers_later` keeps
    only WP8's and WP10's.
  - `space` reads the bus list from `GET /api/buses` (the summary's has no sends or DSP), and reaches every leaf's
    targets for a pattern: each cart on the wall (an empty one too), each output, each show setting, a bus's sends
    and EQ bands.
  - `dispatch` runs a pattern over leaves: a read answers every address it matched, a write reaches each thing
    once and needs one writable kind; 256 values over UDP, 4096 over TCP; a target with nothing to read is passed
    over among several. Queries are never matched.
  - `osc.json`: the `settings` table (17 show settings, each with its type) and `settingsExcluded` (5, with
    reasons), checked against `settings_registry()` by `check-osc-map.mjs`'s new rule 7 (§5.2). The covers of the
    leaves that read the summary, the items or the bus list name those routes. `output/type` and `output/target`
    say how a new type is routed.

  Where the build differs from this guide:
  - §3.6 keeps a model fed by frames, with a debounced summary re-read and times from the meters frame. A read
    here takes every value from REST at that moment instead (the document excepted, above), so it agrees with
    REST by construction. Keeping values between messages, and pushing them, is WP8's.
  - §3.6 re-reads the document on `project_changed`, `item_*`, `items_reordered` and `tabs_changed`. It is also
    read again after `project_migrated`, `settings_patched`, the cart and cart-key ops, `event_connections_changed`,
    a `playback_snapshot`, an overflow, and once it is 5 s old (a save that carries the desktop's document says
    nothing).
  - Writing a bus's `output/type` alone can't move it between kinds, because REST refuses `bus` or `output`
    without a target and drops a target sent with `none`. A new type therefore goes to its own target (`bus`: the
    master bus; `output`: the output the master bus plays to). A bus going to no output takes a type before a
    target (D-38).
  - Touched beyond this WP's list: `server/CMakeLists.txt` and `server/tests/e2e/README.md` (WP7 is now in their
    §2 rows).

  Test results:
  - `osc_state_test` (122 checks, new: the value rules; `current` and `next` against summaries; the state model
    fed frames, its document read again on each kind of change and on age, its queue overflowing, its thread;
    every kind of leaf read and written through a fake API; the queries) and `osc_address_test` (116) pass under
    MSVC `/W4`, every plugin file recompiled with no warning (the address test's one, C4456 from WP6, is gone).
    CTest: 26 suites.
  - `osc-parity-e2e.js` (400 checks, 264 of them new): every leaf but the meters (187 with their forms) read 533
    times across every kind of target and compared with what REST reports at that moment, worked out from REST
    alone; every discrete leaf written, each answering its value on its own address, which REST then holds; the
    30 continuous leaves naming WP9 and the 44 read-only ones refusing a value; patterns over leaves; the eight
    queries against their routes. `osc-commands-e2e.js` (85: a leaf read and a query where WP6 checked the WP7
    error; the read role reading a leaf) passes, as do `osc-net-e2e.js` (103), `osc-apiclient-e2e.js` (56),
    `service-plugins-e2e.js` (38), `server-config-e2e.js` (85 on the release build, 86 on the test-plugin
    build) and `stability-e2e.js` (19, both builds). The Node checks pass: `check-osc-map.mjs` with rule 7, its
    teeth (27, 7 of them new), and `check-api-reference.mjs`.
  - 36 of 36 planted bugs caught, each by the check written for it: 29 by `osc_state_test` alone, 4 by the
    parity e2e alone, 3 by both. The first run caught 33. The three it missed were gaps, now closed: nothing
    checked that a reorder or a removal says the cuelist changed, that `armed` is 0 for a cue Up Next derived
    itself, or that a stopped cue's length is its trimmed one (the unit test's stopped cue had no trim; the
    parity e2e did catch it). Sources byte-identical after.
  - On Linux (GCC 15.2, WSL), `osc_state_test` (122), `osc_address_test` (116), `osc_coerce_test` (40),
    `osc_clients_test` (54), `osc_lanes_test` (13) and the service-registry suite (75) pass under ASan+UBSan and
    under TSan, `osc_state_test`'s thread included. Every plugin file and both test files compile with the
    server's warning flags and no warning: GCC found one MSVC didn't, a `Who` in the address test built without
    the client's address, now given. The sanitizer builds show the warnings WP6 recorded (`<regex>` and
    `-Wtsan`) and the two below, in files WP7 didn't touch.

  Found on the way:
  - `PATCH /api/buses/<id>` with `"output": {"target": null}` answers the JSON library's own message
    (`type must be string, but is null`) rather than naming the field. The plugin sends no target instead. REST is
    unchanged (not this work's to touch).
  - A cue's `duration` field is set by the desktop once it has read the file; an item without it (a show built
    through the API) has a length of 0 in `GET /api/cues` and in OSC until it plays, when the summary has the
    file's. The parity suite's show now carries it, as a real one does.
  - The parity suite's refusal checks ran into the 20-a-second error budget and are paced at 60 ms, as WP6's
    tunnel probes are.
  - GCC 15.2 at `-O1` or `-O2`, with or without a sanitizer, warns `-Wmaybe-uninitialized` four times in WP1's
    `src/osc/codec.cpp` (lines 157 to 178): when an argument is cut short, `be32`/`be64` fail and the decoder
    copies the unset `v` or `bits` into an argument it then discards with the message. Harmless as it runs, but
    reading an indeterminate value is undefined; initialising the four locals to 0 would end it (left for a WP
    that may touch the library). `src/logger.cpp:136` warns `-Wformat-truncation` (not OSC code).

  Left for later WPs:
  - WP8: sending `/liveplay/notify/<op>` and the changed messages (made now, sent nowhere); pushing a written
    value to subscribers. WP9: the continuous leaves' writes. WP10: meters.
  - Preview's mono toggle still reads, then sets the opposite (WP6).
  - Not verified: macOS (Clang), and the e2e suites on Linux.

### WP8: Subscriptions and broadcast-all

- **Scope:** subscribe/unsubscribe, snapshot, classes and rates, flush, byte budgets, slow-TCP disconnect,
  bundles option, booleans option, destinations from config (live).
- **Accept:** a subscriber sees each change once, within 40 ms of the frame for state; time class at its rate
  ±10 %; meters never selected by `//`; a destination added in Settings receives within one flush.
- **Tests:** `osc-subscribe-e2e.js`, `osc-broadcast-e2e.js` (short lease via config for speed).
- **Status:** done 2026-12-13. What was built (the user's decisions, and the choices for review: D-39):
  - `src/plugins/osc/`, new:
    - `subs`: the subscriptions and destinations. A sink is a client (its patterns last as long as it does) or a
      destination from `osc.destinations`. The table keeps the newest value of each address read and, for each
      sink, the addresses whose newest value it hasn't been sent, and its notifications (at most 256; the oldest
      dropped and counted). It works out who a pattern reaches (meters and notifications only when named), the
      snapshot, each sink's rates (each on its own beat) and byte budget, bundles, T and F, and which
      destinations are merged into a UDP client. No sockets, no API and no clock of its own.
    - `watch`: a thread that reads what the sinks' patterns reach, through the leaves' own handlers, and offers it
      to the table: 5 ms after a frame or a kick, at the fastest time rate asked for while a cue is on air, and
      every second whatever happens. Between passes it keeps each route it read until a frame names it or it is
      too old. With the login on, it drops the subscriptions of a client whose token is no longer valid.
  - `net`: a flush every 20 ms (each sink's packets, a TCP client 64 KiB behind skipped, one whose socket has
    taken nothing for 2 s while something waits closed); each destination's host looked up off the I/O thread,
    IPv4 first, and sent to from OSC's UDP socket where that can reach it, else from a socket of its own; the UDP
    socket asks for 1 MiB receive and send buffers and allows broadcast addresses, and reports the receive buffer
    it was given.
  - `dispatch`: `/liveplay/subscribe`, `/liveplay/unsubscribe`, `/liveplay/bundles` and the new
    `/liveplay/booleans ,s tf|int` (D-39), which also turns a bool leaf's read answer into T or F; a command or a
    write that succeeds kicks the watcher; `/liveplay/disconnect` ends the client's subscriptions and resets both
    options. `state` passes every change on (the `doc_patch` ops, `cue_state`, `playback_snapshot`, an overflow)
    and hands its notifications to the table. `space`: a show seeded with the routes the watcher kept.
  - `plugin`: destinations from the settings, applied live (the log says which start and stop being sent to);
    the status adds each client's `subscriptions`, `bundles` and `booleans`, `destinations`, `watch`,
    `udp.receiveBuffer`, and the counters `pushed`, `pushDropped` and `eventsDropped` (`reference.json`, with a new
    `OscDestinationStatus`).
  - `osc.json`: `/liveplay/booleans`; the subscribe and notify docs say what reaches what (D-39).

  Where the build differs from this guide:
  - §3.6 takes the times from the meters frame's playheads. They come from the summary instead, read again at
    the fastest rate a sink asks for, never above the server's meterHz, while a cue is on air (the user's choice,
    D-39), so a pushed time agrees with a read of it.
  - §3.7's flush sends state before time before meter. Notifications and the changed messages go first: they are
    events, each one counted, not a value that can wait for a newer one.
  - §3.7 takes the rate as `,i hz`; any number is taken, rounded to whole times a second.
  - §3.7 merges a client and a destination at the same `ip:port`; the client's port is the one its replies go to
    (`/liveplay/replyPort`), which is where a device listening there receives.
  - A notification reaches only a pattern that starts `/liveplay/notify/`, as a meter only one that starts
    `/liveplay/meter/` (the user's choice, D-39). A meter subscription answers an error naming WP10.
  - New files beyond §2's first layout: `watch.cpp`, `watch.hpp` (now in §2).
  - Touched beyond this WP's list: `docs-site/public/api/reference.json`, `server/CMakeLists.txt` and
    `server/tests/e2e/README.md` (WP8 is now in their §2 rows); `server/tests/e2e/lib/osc-harness.js` gains
    clients that keep each packet with when it came.

  Test results:
  - `osc_subs_test` (93 checks, new: who a pattern reaches; the snapshot; each change once, an unread value kept
    and a gone one forgotten; the rates, the ceiling and the budget's bank and pace; bundles, T and F, a push too
    big for UDP, the notifications' cap; `maxPatternsPerClient`, unsubscribing, forget and retain; destinations
    from the settings and in the table; merges, and a client that unsubscribes everything still sending for the
    destination merged into it; the routes a frame makes stale; the watcher's passes against a
    fake show, its thread after a frame and ticking at 10 Hz while a cue is on air) passes under MSVC `/W4`,
    every plugin file recompiled with no warning. CTest: 27 suites.
  - `osc-subscribe-e2e.js` (71 checks): a change reached a subscriber 6 to 26 ms after the WebSocket frame
    (40 ms allowed); a playing cue's elapsed came 30 times in 3 s at 10 Hz, 12 at 4 Hz and 90 at the 30 Hz cap;
    a big snapshot (80 cues, 134 KB at 16 KB/s) took 8.06 s where the budget says 7.96 s; a TCP subscriber that
    stopped reading was closed after 3.3 s of 6 KB notifications; the login, a revoked token, the lease, the
    status. `osc-broadcast-e2e.js` (42 checks): a destination added in Settings was sent its values 5.3 ms after
    the answer; 12 time values in 3 s at its default 4 Hz and 60 at 20 Hz; a merged one sent each change once. Both
    ran three times, the last against the final build (a change 21.6 and 25.5 ms after its frame). `osc-commands-e2e.js` (85: a meter subscription naming WP10 where it checked WP8's error), the
    parity suite (400), `osc-net-e2e.js` (103), `osc-apiclient-e2e.js` (56), `service-plugins-e2e.js` (38),
    `server-config-e2e.js` (85 on the release build, 86 on the test-plugin build) and `stability-e2e.js` (19,
    both builds) pass. The Node checks pass: `check-osc-map.mjs` (193 addresses), its teeth, and
    `check-api-reference.mjs`.
  - Planted bugs (a scratch runner, as WP7's): 42, each built and run against the suites that should catch it
    (`subs` 23, `watch` 8, `net` 4, `dispatch` 4, `plugin` 2, `state` 1), every file restored byte for byte
    after: all 42 caught. Designing them found three checks missing, added before the run: a token revoked
    under the login (the subscribe suite's last section), a value unread then read again unchanged, and a route
    that fails then answers again. The first run missed two. One was caught by other checks than the one it
    named: the first subscriber's values come from the watcher's first read, so only the second subscriber's
    snapshot shows it. The other was a gap: the merge test unsubscribed while values still waited for the
    client, so its sink was kept either way. It now sends what waits first, and checks that a later change
    still reaches the destination through the client.
  - Linux (WSL Ubuntu-26.04, GCC 15.2, the server's warning flags): every plugin file compiles with no warning.
    The subs test had two missing-initializer warnings, fixed. `osc_subs` (93), `osc_state` (122),
    `osc_address` (116), `osc_coerce` (40), `osc_clients` (54), `osc_lanes` (13) and `service_registry` (75)
    pass under ASan+UBSan and under TSan. A loopback harness (scratch, as WP6's and WP7's) runs the real plugin's
    sockets under both, 10 checks, twice:
    - a UDP snapshot, and a change once;
    - every notification to a TCP client, in bundles;
    - a destination named `localhost` looked up IPv4 first and sent to from OSC's port, and with UDP off from
      a socket of its own;
    - a TCP subscriber with a 4 KB receive buffer that stops reading, closed after 3950 notifications of 6 KB
      (8.7 s);
    - the receive buffer: 1 MiB. WSL's `net.core.rmem_max` is 4 MiB, and asio reports half the kernel's
      figure, which counts the kernel's bookkeeping.

    GCC's other warnings aren't in WP8's code: asio's fences under TSan, libstdc++'s `std::function` and glibc's
    string header at `-O1`, `logger.cpp`, and WP1's `codec.cpp` (open since WP7).

  Found on the way:
  - Once, a scratch server took 10 s to start (a gap after the audio engine started, before the control server
    listened), so the harness gave up waiting for its pidfile; the next start took under a second. Not OSC code;
    the harness's 10 s wait is unchanged.
  - The parity matrix (§5.3) also lists `/liveplay/notify/cue_state`. `cue_state` is a frame of its own, not a
    `doc_patch` op, and osc.json's notify covers don't list it, so nothing sends it; the watcher reads what it
    changes instead (D-39).
  - `//` is large: a three-cue show is 740 values, as every cue is reachable by number, by id, and as
    `selected`, `next` and `current`. A client that wants less names less.

  Left for later WPs:
  - WP9: the continuous leaves' writes. WP10: meters, the meter class's rates, and a destination's `meterHz`
    (read and kept now, unused).
  - Preview's mono toggle still reads, then sets the opposite (WP6).
  - Not verified: macOS (Clang), and the e2e suites on Linux (the harness above runs the plugin's sockets there).

### WP9: Continuous controls

- **Scope:** §3.8 for buses, sends, DSP, master.
- **Accept:** a 1 kHz fader stream for 30 s produces ≤ 50 live calls/s and exactly one PATCH per rest; the saved
  value equals the last sent; no `buses_patched` storm.
- **Tests:** `osc-fader-e2e.js` counts calls via server log/API and checks the saved document.

### WP10: Meters

- **Scope:** `/liveplay/meter/…` from the broadcast loop's `meters` frames (never the engine), `…/norm` leaves.
- **Accept:** a −20 dBFS test signal reads −20 ± 0.5 on `peak` (use `peak_max` for assertions, see
  `server/tests/e2e/README.md`); meters only to clients that named them.
- **Tests:** `osc-meters-e2e.js` (needs an audio device, like the other metering suites).

### WP11: Settings > OSC (client)

- **Scope:** server-tier pane (admin): enable, port, bind, allow-list with roles, destinations with format
  options, live status from `GET /api/osc/status`; owner badge "server"; locales (English keys + existing
  languages).
- **Accept:** `settings-form-placement-tests.js` passes; `npm run build:client` passes; pane read-only under the
  config lock.

### WP12: Docs and release

- **Scope:** finalize `OSC_OVERVIEW.md` (drop "draft", record any changed decisions), an operator-facing
  address reference (docs-site page generated from `osc.json`), `docs/README.md`, 2.7 release notes, a sample
  TouchOSC layout (optional). Then, with the user's go-ahead, the one push of the OSC work (D-32): a CI job
  running the three Node checks, and the existing `build-server.yml`, which builds Windows, macOS (arm64 and x64)
  and Linux once the PR touches `server/**`. That run is the first macOS build of the OSC code.

### WP13: Flood and soak acceptance

- **Scope:** `osc-flood-e2e.js`: while a cue plays, (a) 2 000 fader messages/s for 60 s, (b) 50 subscribed UDP
  clients with `//`, (c) 1 000 malformed packets/s. Compare `GET /api/engine/stats` with a control run.
- **Accept:** `underruns` unchanged, `discontinuities` unchanged, `mutexWaitUsMax` within 2× the control run, REST
  `GO` latency within 2× the control run. **Teeth:** disable coalescing (WP9) and show the test fails.

## 7. Configuration schema

In `liveplay.json` (server tier, sparse, written only for keys an admin set):

```jsonc
"osc": {
  "enabled": false,
  "port": 4482,                 // UDP and TCP
  "bind": "",                   // "" = the server's --bind address
  "udp": true, "tcp": true,
  "allow": [                    // empty = loopback only
    { "cidr": "192.168.1.0/24", "role": "control" },
    { "cidr": "10.0.0.20/32",   "role": "read" }
  ],
  "leaseSeconds": 30,           // 5..600
  "maxClients": 32,             // 1..256
  "maxPatternsPerClient": 256,
  "clientBytesPerSecond": 262144,
  "destinations": [
    { "name": "FOH iPad", "host": "192.168.1.40", "port": 9000, "enabled": true,
      "patterns": ["//"], "timeHz": 4, "meterHz": 10, "booleans": "int", "bundles": false }
  ]
}
```

All of it applies live (D-20). Changing `port`/`bind`/`udp`/`tcp` rebinds; existing TCP clients are closed with a
log line; UDP clients keep their subscriptions.

Ranges and rules, as `ServerConfig` enforces them (WP4; `GET /api/server/config` lists them under `objects`):

| Member | Rule |
|---|---|
| `port` | 1..65535 |
| `bind` | `""` or an IPv4/IPv6 address (stored canonical; no host names, no zone) |
| `allow` | 0..256 entries; `cidr` (a network or one address, stored as a network; address bits past the prefix refused, naming the network meant; unique) and `role` (`control` or `read`) both required |
| `leaseSeconds` | 5..600 |
| `maxClients` | 1..256 |
| `maxPatternsPerClient` | 1..4096 |
| `clientBytesPerSecond` | 16384..67108864 |
| `destinations` | 0..64 entries; `name` (1..64 characters, unique ignoring case), `host` (an IP address or a DNS name) and `port` required; `patterns` 1..64 valid OSC patterns; `timeHz`, `meterHz` 1..120 (never faster than the server's `meterHz` at run time); `booleans` `int` or `tf` |

A PATCH merges `osc` member by member; a null member goes back to its default, `"osc": null` clears it all. A bad
member is dropped and named by its path (`osc.allow[1].cidr (…)`) while the good ones land; a list is replaced
whole, so it is refused whole. The file stays sparse: only members somebody set, and list entries as given.

## 8. Coding rules

**Real-time safety**
- Nothing here runs on the render thread or a device callback; nothing calls the engine. Meter values come only
  from `meters` frames.
- The virtual-session callback does one thing: move the frame string into a bounded queue (drop oldest *meters*
  frame when full; never drop `doc_patch`/`cue_state`; if those overflow, set a resync flag and re-seed from REST).
- Continuous controls are coalesced (§3.8). Never send a PATCH per message.

**Threads**
- I/O thread: one asio `io_context` (UDP, TCP accept, TCP sessions, the 20 ms flush timer). Never calls `ApiClient`.
- Dispatcher: 4 threads, one ordered lane per client (like the event dispatcher's lanes).
- State thread: drains the frame queue, updates the state model, marks dirty leaves.
- Shared state is guarded by one mutex held only for in-memory work; never across `ApiClient` calls.

**Back-pressure**
- UDP sends never block (`async_send_to`; a full socket buffer drops the packet and counts it).
- Per-client byte budget per second; state is a dirty set so it can't grow; notify frames queue with a cap
  (drop-oldest, counted).
- A TCP client over budget for 2 s is closed with a log line.

**Errors**
- Malformed packet: drop, count, log the first per source per minute; no reply (the address can't be trusted).
- Unknown address, wrong type, refused, API error: error reply (§3.4).
- Exceptions are caught at every thread boundary and logged; a handler failure never stops the plugin.
- The plugin refuses to start (logged, server keeps running) if `osc.json` and the handlers disagree.

**Logging** (`Logger`, prefix `OSC:`)
- info: enable/disable, bind/rebind, client admitted/expired/closed, destination changes.
- debug: every command (address, client, result), like `Logger::api_request`.
- warn: refused clients (rate-limited), budget drops, resyncs.
- Never log tokens or `/liveplay/connect` arguments.

**Style:** match the server code: a header block per file saying what and why; comments explain why; operator-readable
error messages ("bus 'drums' not found", not "404").

## 9. Test plan and tooling

| Layer | Tool | Where |
|---|---|---|
| Unit | CTest executables (`-DLIVEPLAY_BUILD_TESTS=ON`) | `server/tests/osc_*_test.cpp` |
| Sanitizers | MSVC ASan (works here; copy the matching `clang_rt.asan_dynamic-x86_64.dll`), or clang ASan/UBSan on macOS/Linux | WP1, WP5, WP6 |
| Integration | Node scripts with `dgram`/`net` and `server/tests/e2e/lib/osc.js` (no new npm dependency) | `server/tests/e2e/osc-*.js`, listed in its README |
| Engine impact | `GET /api/engine/stats` before/after | WP13 |
| Parity | `check-osc-map.mjs` (static) + `osc-parity-e2e.js` (live) | WP0, WP6, WP7 |

**Everything runs locally (D-32).** There is no GitHub CI during the OSC work, and nothing is pushed until the
end (WP12). Each WP ends by running, on the Windows dev machine:

1. `node docs-site/scripts/check-api-reference.mjs`, `check-osc-map.mjs`, `check-osc-map.test.mjs`.
2. `npm run server:build` with `-DLIVEPLAY_BUILD_TESTS=ON`, then CTest, or the test executables directly. Stop the
   dev server first: a running exe makes the link fail with LNK1104.
3. The WP's e2e suites against a scratch server: `--port` spare (never 4480), `--data-dir` scratch, OSC on a
   spare port **bound to 127.0.0.1**. Binding a new executable to a LAN interface raises a Windows Firewall prompt
   mid-test.
4. From WP1 on: `events-e2e.js` (the `osc` event plugin must behave as before). `xair-e2e.js` needs the mixer:
   run it when the user has it connected, else list it as not run.

What local runs can't cover, and what to do about it:

- **Windows Smart App Control**: the user turned it off on 2026-12-01 for this work; their Windows lets it be
  turned back on. If builds start failing with "Permission denied" or "An Application Control policy has blocked
  this file", it is back on. When on, it blocks unsigned executables and DLLs it hasn't seen before, by
  reputation. It blocked the new `liveplay-server.exe`, one of four
  new test executables, Chocolatey's `ninja.exe`, and earlier the bundled `libsodium.dll`/`z.dll` and temp copies
  that e2e suites make. It has no per-path allow-list: Defender exclusions don't affect it. Until it's off, run
  unit tests in WSL (`g++` with `-fsanitize=address,undefined`), configure with Visual Studio's own Ninja
  (`-DCMAKE_MAKE_PROGRAM=…/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe`), and list Windows runs
  that were blocked as not run. Never alter a binary to get it past the block.

- **macOS** (arm64, x64): no local build. Keep the OSC code to standard C++20, asio and nlohmann/json, with no
  platform APIs and no `#ifdef _WIN32` in protocol code. The first macOS build is CI at the end. Clang differences
  are usually missing includes.
- **Linux**: WSL (Ubuntu) is installed on the dev machine. Build with GCC there for the socket and framing
  WPs (WP1, WP5), and once before WP12. The first build compiles the vcpkg dependencies from source, so it is
  slow once.
- **Audio-dependent assertions** (meter values in WP10, live fader levels in WP9) need a real playback device,
  which the dev machine has and CI runners don't. Local runs are the better test here.
- **Node 20**, which CI uses, versus the local Node 24: keep the scripts to Node 20 features.

**Manual recipes**

```sh
# liblo tools (Linux: apt install liblo-tools; macOS: brew install liblo). Windows: WSL, or the Node helper below.
oscdump 9000 &                                   # listen for replies on 9000
oscsend localhost 4482 /liveplay/replyPort i 9000
oscsend localhost 4482 /liveplay/ping s hello    # → /liveplay/pong "hello"
oscsend localhost 4482 /liveplay/bus/master/gain # → /liveplay/bus/master/gain f -6.0
oscsend localhost 4482 /liveplay/subscribe s '/liveplay/cue/current/{name,remaining}'
oscsend localhost 4482 /liveplay/go f 1.0        # press
oscsend localhost 4482 /liveplay/go f 0.0        # release: nothing happens

# Node helper, printing what comes back within a second (T F N I take a placeholder value):
node server/tests/e2e/lib/osc.js send 127.0.0.1 4482 /liveplay/ping s hello   # → /liveplay/pong ,s hello
```

GUI: Protokol (Hexler) to watch traffic; TouchOSC to try faders and buttons against real press/release behaviour.

**Flood recipe:** WP13's script; run it against a static build if Windows Smart App Control blocks fresh unsigned
binaries (see `docs/osc/_discovery-notes.md` and the repo's verification notes).

## 10. Definition of done (for the whole feature)

- [ ] `check-api-reference.mjs`, `check-osc-map.mjs` and `check-osc-map.test.mjs` pass locally, then in the CI run
      at the end (D-32); every catalog entry classified.
- [ ] Built with GCC in WSL at least once before the push; CI's macOS and Linux builds green.
- [ ] Every curated address exercised by `osc-parity-e2e.js`; every readable leaf equals REST.
- [ ] Unit suites pass under a sanitizer; the mutation test runs clean.
- [ ] WP13 flood acceptance met, with the teeth-check.
- [ ] OSC off by default verified (no socket bound on a fresh data directory).
- [ ] Login-on behaviour verified: no token, no control; revoked token stops working mid-session.
- [ ] No forbidden includes in the plugin; no change under `server/src/audio/`; ProjectState changed only for bus
      numbers (WP4b).
- [ ] Bus numbers survive save/reload/reorder; a 2.6 show gets numbers on load; 2.6 still opens a 2.7 show.
- [ ] Send faders audible while moving (live route), saved once at rest.
- [ ] Event plugins (`osc`, `xair`) unchanged in behaviour (their e2e passes).
- [ ] Verified on Windows; macOS/Linux verified or explicitly listed as untested with reasons.
- [ ] Docs: overview finalized, operator address reference, `docs/README.md` entry, 2.7 release notes.

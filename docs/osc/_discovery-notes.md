# OSC interface: discovery notes (scratch)

Working notes for the OSC control and feedback plan. Not a deliverable; kept so the
findings survive context resets. Base: `main` at `13eca7a` (tag `v2.6.0`, released
2026-11-28). Target release for OSC: **2.7.0** (decided 2026-11-30). Line numbers are
for that commit.

## 0. Repo state (Phase 0, 2026-11-30)

- `main` = `origin/main` = `upstream/main` = `13eca7a` "Merge pull request #93". Tagged `v2.6.0`.
- `upstream/2.6.0-dev` is fully merged into main (main is one merge commit ahead).
  `origin/2.6.0-dev` was deleted upstream of the fork and pruned.
- Local `2.6.0-dev` (5 behind main) and `fix/2.6.0-rc2-audit` (7 behind) are stale; nothing on them that main lacks.
- No `2.7.0-dev` branch exists yet on either remote.

## 1. Stack and conventions

- Server: C++20, CMake + vcpkg (`server/vcpkg.json`), Crow (HTTP + WS, standalone asio), nlohmann/json,
  miniaudio, RtMidi, libsodium, cpp-httplib (HTTP *client*, used by the `http` event plugin), TagLib, miniz.
- Client: Nuxt 4 / Vue 3 renderer in Electron (`client/`). No `vue-tsc`.
- Dependency policy (`docs/EVENT_PLUGINS.md` §5 step 5): prefer header-only or already-linked; no `version>=`
  unless needed; Linux system packages must be added to both workflows.
- Tests: server unit suites are standalone exes registered with CTest (`-DLIVEPLAY_BUILD_TESTS=ON`, 14 suites,
  `server/CMakeLists.txt:270`); integration suites are Node scripts in `server/tests/e2e/*.js` that drive a live
  server over REST + WS (`server/tests/e2e/README.md`); client checks are Node scripts in `client/tests/`.
- **CI runs no tests.** `.github/workflows/build-server.yml` builds and smoke-tests `--help` only;
  `check-api-reference.mjs` is not run in CI either. (Flag: a parity check needs a CI home.)
- Docs: flat `docs/*.md` with UPPER_SNAKE names, indexed by the table in `docs/README.md`. Terse, tables,
  operator-plain English, no emoji. `docs/EVENT_PLUGINS.md` is the model for a developer guide.
  The API reference is the only HTTP/WS contract doc: `docs-site/public/api/reference.json`.
- Versioning: root `package.json` `version` (2.6.0) drives release automation (`scripts/version.js`);
  "what's new" lives in `docs-site/app/data/releases.ts`. No CHANGELOG file.
- LivePlay ships on Windows, macOS (x64 + arm64) and Linux (`.github/workflows/build-*.yml`).

## 2. API surface (the parity universe)

**There is a machine-readable catalog**: `docs-site/public/api/reference.json` with
`endpoints[]` (methods, path, title, category, auth, apiToken, fields[5-col], request, response,
notes, errors, sourceLine), `schemas[]` (30), and `websocket.{commands, events, patches}`.

**It is already held to the source by a check**: `node docs-site/scripts/check-api-reference.mjs`
regex-scans `CROW_ROUTE`s, the WS dispatcher's `type == "..."` branches, and every `{"type", ...}` /
`{"op", ...}` frame builder, and asserts set-equality with the catalog. Run 2026-11-30:

```
HTTP: 134 application registrations, 142 method/path pairs; plus 1 Crow static route = 143 documented.
WebSocket: 22 commands, 8 server frame types, 34 doc_patch operations; all documented.
Catalog: 30 shared schemas
```

=> An OSC parity check can be *the same pattern one level up*: an OSC mapping file keyed by
`"METHOD /path"`, `ws:<type>`, `frame:<type>`, `patch:<op>`, asserted set-equal against the catalog
(every entry mapped or explicitly excluded with a reason).

### 2.1 Control/observe channels that exist

| Channel | Where | Notes |
|---|---|---|
| REST (Crow) | `server/src/net/control_server.cpp` `install_routes` (6175-line file) | 142 method/path pairs, inline lambdas; **no shared command layer** beneath them |
| WebSocket `/ws` | `control_server.cpp:5949` route; dispatcher `handle_ws_message` at `:1869` | 22 commands, JSON frames |
| WS server frames | `broadcast_loop` `:1170`, `broadcast_doc_patch` `:1481` | `meters` (meterHz, default 30, max 120), `cue_state` (edges, scanned per tick: fast transitions can be missed), `playback_snapshot` (once per connect), `analyser`, `doc_patch` (34 ops), `pong`, `error`, `analyser_subscribed` |
| LAN discovery beacon | `server/src/net/discovery.cpp`, UDP 4481 | announce only |
| Event plugins (outbound) | `server/src/events/` | cue-fired actions; see §4 |
| CLI | `main.cpp` flags | boot config only |
| Desktop MIDI input | Electron main process (`userData/midi-config.json`) | client-side, machine-local; not a server API |

Endpoint categories (count): Server and authentication (10), Users and API tokens (10), Configuration and
preferences (8), Transport and selection (15), Projects (10), Playlist items and carts (15), Audio devices and
engine cues (12), Master and preview (12), Buses, DSP and outputs (11), Low-level mixer and routing (9),
Filesystem and media (10), Project archives (3), Events (7), framework static (1).

WS commands: `play stop pause resume seek stop_all stop_current go gain fade set_next_item set_selection
select_step set_show_mode set_locale set_meter_hz set_analyser bus_gain bus_mute bus_pfl ping set_view`.
Most reply nothing ("observe state/events").

doc_patch ops: `project_changed project_migrated item_added item_updated item_removed items_reordered
cart_slot_set cart_slot_cleared settings_patched buses_patched outputs_changed bus_pfl_changed
bus_pfl_cleared monitor_mono_changed preview_started preview_stopped master_gain_changed limiter_changed
output_channel_gain_changed next_item_set selection_changed show_mode_changed locale_changed
meter_hz_changed prefs_changed waveform_ready waveform_failed advance_pending event_fired
event_connections_changed tabs_changed cart_keys_changed client_views client_view_id`.

### 2.2 Feedback is assembled by the client, not served

There is no "subscribe to property X". A consumer reconstructs state from:
`GET /api/state/summary` (control-surface snapshot: project, playing[] with
playhead/elapsed/duration/remaining, next, selection, ui, master, cart[], buses[], server, preview),
`playback_snapshot` on connect, `cue_state` edges, `meters` (playheads ride in `meters.items[]`),
and `doc_patch` notifications that often say "something changed, re-fetch" (`project_changed`,
`buses_patched` carries the full bus array). The Companion module does exactly this
(`../companion-module-liveplay-liveplay/src/main.ts:423-620`: WS edges + debounced summary
re-fetch + document re-fetch on item patches; "never polled").

=> **The OSC bridge's central component is a state model that consumes the API stream, diffs, and
emits per-address changes.** That is true wherever it is hosted.

Gaps in what the stream says (relevant to OSC feedback):
- Derived "Up Next" (no armed override) has no edge; `next_item_set` covers only the override.
  `summary.next` is computed per request. Feedback for `next` needs re-derivation after cue edges.
- `cue_state` can miss a transition shorter than one broadcast tick (documented).
- `meters` frames are the only playhead source; remaining time = duration - (playhead - inPoint) etc.;
  the summary computes it, the frames do not.
- Meter reads in the engine are **consuming** (`read_master_meter_consume`, `meter_snapshot_consume_lanes`):
  only `broadcast_loop` may read them. Any OSC meter feed must take values from that loop's frame, never
  read the engine itself, or it steals peaks from every other client.

### 2.3 Auth and principals

- `AuthGuard` middleware `control_server.cpp:90`; `access_for()` `:819` (Public / User / Admin, default deny
  → User); `api_token_forbidden()` `:908` (tokens: no fs, upload, export/import, prefs, logout_all,
  auth/required, tokens, avatar, users export/import); tokens may not write `/api/events/connections` (`:1019`).
- Auth is **off by default** (no accounts). First account enables it. With it off, every route is open.
- `after_handle` masks secrets in every JSON response (`:943`). **Crow's `app.handle_full()` does not run
  middleware**, so an in-process "synthetic request" dispatcher would bypass both auth and masking. Do not
  build parity that way.
- WS sessions: `ClientSession` `:145` (id, remote_ip, locale, meter_hz, view, principal, is_api…), listed by
  `GET /api/clients` (admin). An OSC client is not a WS session today, so it would be invisible there.

### 2.4 Cost hazards for a high-rate control source

- WS `bus_gain` (`:2154`) = `patch_bus` + broadcast **the whole `full_document()` buses array** per message;
  `full_document()` (`project_state.cpp:3176`) copies the entire document under the state mutex.
- The desktop's own fader avoids this: during a drag it calls the strip-only live route
  `POST /api/mixers/<mixerId>/gain` (no document write, no broadcast), and PATCHes `/api/buses/<id>`
  once the gesture has been still 250 ms (`client/app/components/MixerStrip.vue:277-304`). Pan uses
  `POST /api/buses/<id>/pan` live, DSP `POST /api/buses/<id>/dsp` live (both "client-internal (D16)"
  per the header comment in `control_server.hpp`).
- Render thread takes the engine mutex twice per block; every control op takes the same mutex
  (`engine.hpp:199` `mutex_wait_us_max`). A fader flood = engine-mutex contention. => OSC input must
  coalesce continuous controls (latest-value-wins per target per tick) and use the live+settle pattern.
- Crow pins each connection to one I/O thread; a slow handler stalls every connection on that thread
  (memory note from the 2.6.0 audit).

## 3. Data model and addressing

| Thing | Identity | Other addresses |
|---|---|---|
| Playlist item (audio/group) | `uuid` (document identity) | **index path**: zero-based child indices, top level = global `items[]` across all tabs (`resolve_index_path_locked`, `project_state.cpp:4138`); REST accepts `0,1` or `0/1` (`/api/project/items/by-index/<path>`, `control_server.cpp:5670`) and body `{"index":[0,1]}` (`/api/transport/play_index`) |
| | engine `cueId` | runtime only, changes on reload; WS commands accept `cue_id` |
| | display number | UI shows each path part + `settings.indexDisplayStart` (0..1e6, per show; `client/app/utils/indexDisplay.ts`). "2,35" in the UI is display numbering. API is always zero-based. |
| | name | `displayName`, not unique; **no name addressing exists** |
| Cart | raw slot 0..6399 (page owns a 64-slot block from `slotBase`; stable across page reorder) | `page,cart` zero-based (`/api/transport/cart/<page>/<cart>/*`, page = tab order, changes on reorder); cart items' index is `[-1, slot]`; also by item uuid |
| Playlist tab / cart page | `id` | order in `playlistTabs[]` / `cartPages[]` |
| Bus | `id` (`"master"`, `"preview"` reserved, `project_state.hpp:321`) | engine `mixerId` (runtime) |
| Master output channel | integer index | |
| Shortcuts | selection (`/api/selection`), armed next (`set_next_item`), derived next (`summary.next`), "current" = most recently fired still sounding (`stop_current`) | `goContinuesFrom` earliest/latest decides GO's anchor |

**OSC address constraint:** OSC 1.0 forbids `,` (and space, `#`, `*`, `/`, `?`, `[`, `]`, `{`, `}`) inside an
address part, so `2,35` cannot appear verbatim in an OSC address. Options: path segments
(`/.../index/2/35/...`, variable depth), a dot form (`2.35`, legal), or an argument.

Transport states: `stopped/playing/fading_in/fading_out/paused` (strings in summary; ints 0..4 in WS).
Times: seconds (float) everywhere in the API; fades in ms in some commands (`fade_ms`), seconds in items.
Levels: dB everywhere for buses/master/sends (-120 floor); item `volume` is **linear** (1 = unity, UI 0..2).
LTC per cue: `ltcEnabled`, `ltcStartTimecode` "HH:MM:SS:FF", `ltcFrameRate` enum 0..4. No live timecode readback.

## 4. Plugin system: can it host OSC?

**What "plugin" means here:** an *event plugin*, a C++ class compiled into the server
(`server/include/liveplay/events/plugin.hpp`), registered in `server/src/events/builtin_plugins.cpp`,
instantiated by `ProjectState` (`project_state.cpp:1668`). Contract: `id()`, `schema()`, `execute(Job)`,
optional `stop()`, `reset()`, `discover()`, `options()`.

| Capability needed for OSC | Event plugin today |
|---|---|
| Discovered/loaded dynamically | No: compiled in, static list |
| Lifecycle: start a listener at boot | No `start()`; only `stop()`/`reset()`. A factory *can* spawn threads (X Air plugin has a network thread), but nothing is designed for it |
| Inbound network socket | Not prohibited (asio available), but no precedent for a server-style listener |
| Subscribe to state changes / events | **No.** `Host` has no observer; doc_patch frames are emitted at the route layer in `ControlServer`, which plugins never see |
| Reach the API | **No.** `Host` exposes ~15 verbs (play/stop/pause/resume/arm/stop_all, cue offset, buses read, set_bus_live, patch_bus, master gain, one setting). No selection, items, carts, tabs, project, preview, meters, settings, devices… |
| Own config + persistence | Only per-show `eventConnections` (show content). No server-level plugin config |
| Config UI | Schema forms for event actions/connections only |
| In/out of process | In-process, same address space as the audio engine |

Plugin docs say: "If yours needs more, add a small verb-shaped method here [Host]". Reaching parity that
way means re-expressing ~200 API entries as Host verbs: a second API that drifts from the first.

**Conclusion:** the event-plugin system cannot host an OSC interface with parity. Viable hosts:
(A) a sidecar process that is an ordinary REST+WS client (like Companion), (B) an in-process module that is
nonetheless an *API client* (talks REST+WS to its own server over loopback, through the real door), or
(C) a core module calling `ProjectState`/engine directly. Discussed in Phase 3.

Reusable pieces: `liveplay/events/osc.hpp` codec (OSC 1.0 message encode/decode, `i f s b T F N`;
**no bundles, no `h d t c r m I`, no pattern matching, no SLIP/length-prefix framing**);
`liveplay/events/helpers.hpp` (`local_ipv4_interfaces`, `local_address_for`, `Ramps`); asio via Crow;
cpp-httplib (HTTP client). **No WebSocket client** library is present.

## 5. Real-time constraints

- Threads (`server/README.md` "Threads and real-time boundaries"): Crow I/O workers, broadcast thread,
  engine render thread, miniaudio callbacks, decode workers, sequencer, loader, dispatcher scheduler + lanes,
  Ramps threads.
- Rules: no filesystem, blocking locks or allocation in audio callbacks; topology built on control side and
  published as atomic snapshots; DSP coefficients double-buffered; aux send gains are atomics
  (`LiveSendGains`, `engine.hpp:250`) so fades don't rebuild topology.
- OSC never runs on the render thread in any design. The real risk is **indirect**: engine-mutex contention
  and `ProjectState` mutex hold times from high-rate control, and Crow I/O thread stalls. Mitigation:
  coalesce + live/settle pattern + bounded queues.

## 6. Existing external consumers

- Companion module `companion-module-liveplay-liveplay` (branch `1.2.0`, `0c6ac96`): REST + WS, API token,
  meter thinning via `set_meter_hz`, summary-driven. Its `companion/HELP.md` is the consumer's view.
- API tokens were designed for exactly these consumers ("Companion — FOH rack", comments `:208`).
- `GET /api/state/summary` is explicitly "compact control-surface state".
- Existing OSC in LivePlay is **outbound only** (event plugins `osc`, `xair`).

## 6b. Fader law

Desktop faders map dB to travel **linearly from -60 to +12 dB, no taper** (`client/app/utils/meterScale.ts:15-17`,
"the fader and the meter map dB to position the same way"). A normalized OSC fader can be exactly
`pos = (dB + 60) / 72`, with 0.0 = the fader's floor (the API floor is -120 dB / off).

## 6c. Prior art (Phase 2, verified 2026-11-30)

Verification status: **V** = read from the vendor/spec document; **P** = partial (search index of the official
page, page itself not fetchable); **U** = not verified (fetch refused).

| System | Source | Status |
|---|---|---|
| OSC 1.0 spec | opensoundcontrol.stanford.edu/spec-1_0.html | V |
| OSC 1.1 (Freed & Schmeder, NIME 2009) | zenodo.org/records/1177517 (PDF) | V |
| QLab 5 | qlab.app/docs/v5/scripting/osc-dictionary-v5/, /osc-queries/, /fundamentals/workspace-settings/ | V (cue-shortcut and wildcard details P) |
| X32/M32 | Maillot, *Unofficial X32/M32 OSC Remote Protocol* v0.64 (2016), the de facto reference | V |
| ETC Eos | support.etcconnect.com TCP port article; blog.etcconnect.com 2019/02 OSC part II; Ion Xe manual (manualslib p.541-544) | V for transport, namespace, ping, levels, button edges; P for subscribe/filter; U for /eos/get reply shapes |
| grandMA3 2.3/2.4 | help.malighting.com remote_inputs_osc, osc_advanced_examples | V |
| Resolume | resolume.com/support/en/osc | V |
| disguise | help.disguise.one/designer/devices/osc-device/ | V (device only) |
| Bitfocus Companion | companion.free/user-guide/v4.3/remote-control/osc-control | V |
| DiGiCo | 2018 press release only | V (no protocol detail published) |
| Yamaha DM7 / RIVAGE PM | OSC spec PDFs | U (HTTP 403) |
| Allen & Heath, Millumin | none found / external wiki not read | U |

### Facts that shape the design

**OSC 1.0 (V):** address parts may not contain space `# * , / ? [ ] { }`; `.` and `-` are legal.
Patterns: `?`, `*` (within one part), `[abc]`/`[a-z]`/`[!…]`, `{foo,bar}`; a message is dispatched to every
matching method; order across matches unspecified. Types required `i f s b`; optional `h t d S c r m T F N I [ ]`;
"discard any message whose type tag string contains unrecognized tags"; "be robust" to a missing type tag string.
Bundles: `#bundle` + timetag (1 = immediately) + size-prefixed elements, nestable; messages in a bundle
"should" be applied atomically, in order. TCP framing in 1.0: int32 size prefix.

**OSC 1.1 (V):** encoding unchanged; required types become `i f s b T F N I t` (`I` = Impulse/bang);
`//` = multi-level wildcard ("matching across disparate branches … at any depth"); timetag semantics left
unspecified (only "1 = immediately" kept); **streams (TCP, serial) "are now required to employ SLIP (RFC1055)
with a double END character encoding"**; OSC is "a content format": query, eventing and security are
higher-level protocols left to applications. DNS-SD `_osc._udp` / `_osc._tcp` with TXT `version`, `framing`,
`types`, `uri`.

**QLab 5 (V):** `/workspace/{id}/…` prefix optional (unprefixed goes to every workspace on the port);
`/cue/{number}/…`, shortcuts `selected`, `playhead`, `active` (P). **Read = send the address with no args;
write = same address with an arg.** Relative `/+ delta`, `/- delta`, `/toggle`; `/live` suffix = change not
saved/undoable (the desktop-fader idea). Replies: `/reply/{invoked address} json` with `workspace_id`, `address`,
`status` (`ok`/`error`/`denied`), `data`; only for queries unless `/alwaysReply 1`; `/replyFormat` template.
`/updates 1|0`: pushes **invalidations** (`/update/workspace/{id}/cue_id/{id}` = "reload that cue"), the only
data being the playback-position cue id. UDP clients dropped after 61 s idle; any message keeps alive
(`/thump`), or `/udpKeepAlive true`; TCP: no timeout. `/connect {4-digit passcode}`, per-passcode View/Edit/
Control; no-passcode access off by default; growing delay after bad passcodes. Port 53000 UDP+TCP; UDP replies
to 53001 unless `/udpReplyPort`; **TCP uses SLIP (OSC 1.1)**; plain-text UDP on 53535 (no replies). Large JSON
replies need TCP. Booleans accepted as number/string/T/F.

**X32 (V):** read = address with no args → value on the same address. `/xremote`: all changes pushed to the
client for ~10 s; max 4 clients; must be renewed. `/subscribe ,si <address> [tf]` (tf thins updates over the
10 s lease), `/formatsubscribe` (named, wildcarded ranges, packed blob), `/batchsubscribe`, `/renew ,s name`,
`/unsubscribe`. Unrenewed subscriptions are forgotten after 10 s. Meters: `/meters` → blob of **little-endian**
floats inside a big-endian protocol (a known foot-gun), ~50 ms, 10 s lease. Fader `level` = float 0..1 in four
linear-dB segments (-∞..-60, -60..-30, -30..-10, -10..+10). Enums as ints; mute as int. UDP only, port 10023.
No auth.

**ETC Eos (V/P):** everything under `/eos/…`, per-user `/eos/user/<n>/…`; output under a separate root
`/eos/out/…` (implicit output, e.g. `/eos/out/event/cue/<list>/<cue>/fire`). `/eos/ping [args]` →
`/eos/out/ping [same args]`. TCP 3032, Eos is TCP server only; per-port choice of **OSC 1.0 length-prefix
(default) or OSC 1.1 SLIP**; 3037 = "Third Party OSC" SLIP. UDP "not preferred, as messages may be dropped or
delivered out of order"; recommended ports 4703-4727 or 8000/8001. Levels 0-100; buttons `1.0` = down,
`0.0` = up, and a no-arg press gets sent twice as 1.0/0.0. (P) `/eos/subscribe/param/<p>` int 1/0, and
`/eos/filter/add` to limit implicit output.

**grandMA3 (V):** optional prefix (no slashes), prepended on output and required on input when set; per-line
Receive/Send flags, destination IP (broadcast allowed), UDP or TCP, one port per line; i/f/s/T/F, no bundles;
faders 0-100 (remappable `FaderRange`); keys 1/T press, 0/F release; feedback is **pushed to configured
destinations** on different (enumerated) addresses with a source-type arg. Claims OSC 1.1.

**Resolume (V):** normalized 0..1 floats; absolute value with a leading `"a"` arg; relative `"+" "-" "*"`;
**query = send the string `"?"`**, reply on the same address; OSC output to Localhost/Broadcast/IP with
"Output All OSC Messages"; optional bundles. Port 7000.

**disguise (V, device):** one receive port (7401) with IP filter; multiple **send targets** (7400) each with an
enabled flag; output "queued and sent once per frame" (coalescing); optional bundles.

**Companion (V):** inbound only; `/location/<page>/<row>/<column>/press|down|up|rotate-left|rotate-right`,
`/style/text`, `/custom-variable/<name>/value`; port 12321; no feedback channel.

### Comparison

| Concern | QLab | X32 | Eos | grandMA3 | Resolume/disguise |
|---|---|---|---|---|---|
| Subscription | `/updates 1` invalidations; UDP idle timeout 61 s | `/xremote` all-changes lease 10 s; `/subscribe` per address, lease 10 s | implicit output always on; subscribe/filter to narrow (P) | none: push to configured lines | none: push to configured targets |
| Query | no-arg = read | no-arg = read | `/eos/get/…` (U) | none | `"?"` string arg |
| Reply addressing | `/reply/<address>` + JSON | same address | `/eos/out/…` root | enumerated out addresses | same address |
| Value normalization | units (dB, s) | 0..1 with dB segments | 0-100 | 0-100 | 0..1 |
| Transport | UDP + TCP-SLIP | UDP | UDP + TCP (1.0 or SLIP) | UDP or TCP | UDP |
| Auth | 4-digit passcode, View/Edit/Control | none | none | none | none / IP filter |

## 7. Things that look wrong or worth flagging

1. CI runs neither the unit suites nor `check-api-reference.mjs`.
2. `catalog sourceLine` is `undefined` for ~20 newer endpoints (stop_current, cart page routes, tabs,
   cart-keys, events, media) — harmless for parity but the field is unreliable.
3. Two catalog entries share the title "Set Preview mono audition" (`/api/preview/mono` and
   `/api/monitor/mono`): an alias, so OSC should map one address to both or note the alias.
4. `control_server.hpp` header comment is stale (says meters "~60Hz"; lists a subset of routes).
5. WS `bus_gain` broadcasts the entire buses array per message (cost, see §2.4) — fine for a human, not for a
   control surface; the desktop itself avoids it.
6. `EVENT_PLUGINS.md` line 5 says "LivePlay ships four" plugins, then lists five.
7. **No live route for aux send levels.** Gain has `POST /api/mixers/<id>/gain`, pan `POST /api/buses/<id>/pan`,
   DSP `POST /api/buses/<id>/dsp`, but a send level can only change through `PATCH /api/buses/<id>` (which
   replaces the whole `sends` list, saves, and broadcasts every bus). Event plugins can do it live through
   `Host::set_bus_live({"send":{id,levelDb}})`, so the engine supports it; the REST API just doesn't expose it.
   An OSC send fader would be silent until it rests. (Resolved by D-23: a live send route, WP4b.)

## 8. Status (2026-11-30)

Phases 0-2 done. Phase 3: seven rounds of decisions (D-00..D-30, logged in `OSC_OVERVIEW.md`). Both documents
at revision 2, approved 2026-12-01: `OSC_OVERVIEW.md`, `OSC_DEV_GUIDE.md` (parity matrix generated by
`_gen-parity-matrix.mjs`: 207 entries, C=89 T=44 X=38 I=5 N=31). Committed on `feat/osc`, indexed from
`docs/README.md`.
Core changes added in round 6: live send route (D-23) and bus numbers (D-26), both in WP4b.

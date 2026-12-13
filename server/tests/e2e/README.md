# Audio and server integration checks

These scripts drive server HTTP/WebSocket interfaces. Many measure real rendered audio and need a working playback device; a silent render path cannot validate routing or dynamics.

Use a dedicated test server and disposable projects. Suites can change the active project, routing, output maps, users, preferences or boot files. Keep their console output to diagnose failures.

## Setup

From the repository root:

```sh
npm run server:build
node server/tests/e2e/gen-signal.js test-signal.wav
node server/tests/e2e/gen-wide-signal.js test-wide.wav
npm run server:run -- --port 4500
```

In another terminal, supply the port and absolute signal path:

```sh
node server/tests/e2e/pfl-e2e.js 4500 /absolute/path/test-signal.wav
node server/tests/e2e/width-e2e.js 4500 /absolute/path/test-wide.wav
```

On Windows, use a path such as `C:/Tests/test-signal.wav`. The ordinary signal has identical stereo lanes; width checks need the separate wide signal. Do not commit generated audio.

## Suites using a running server

Unless shown otherwise, arguments are `<port> <wavPath>`.

These take only a port, or start a server of their own: `media-import-e2e.js <port>`, `tabs-e2e.js <port>`, `event-presets-e2e.js <port> [serverExe]`, `stability-e2e.js <port> [serverExe] [soakSeconds]`, `audit-fixes-e2e.js <port> [serverExe]` and `credentials-e2e.js <port> [serverExe]`. The last four own their server, so give them a free port; `credentials-e2e.js` also uses the next two ports: a second server that stands in for another machine, and a third whose key file is unusable. None of them needs an audible signal. For `xair-e2e.js`, `XAIR_STRIPS_ONLY=1` writes to the two named strips and nothing else on the desk.

| Script | Coverage / special arguments |
|---|---|
| `pfl-e2e.js` | Pre-fader/pre-mute listening and program isolation |
| `roles-e2e.js` | Master/Preview roles, binding and role moves; bus numbers (OSC WP4b): lowest free on creation, unchanged by role moves and reorders, the old holder numbered, renumber refusals (400, 409 naming the bus) |
| `preview-sends-e2e.js` | Preview promotion with incoming/outgoing sends and atomic refusals; `<port>`, no audio required |
| `filters-e2e.js` | Filter processing |
| `eq-analyser-e2e.js` | EQ and analyser delivery |
| `gate-e2e.js` | Gate behavior and timing |
| `comp-e2e.js` | Compression and gain reduction |
| `width-e2e.js` | Stereo width, balance and mono-check; use wide signal |
| `reroute-e2e.js` | Cue rerouting |
| `busbus-e2e.js` | Bus graph; `<port> <wavPath> <widePath>` |
| `sends-e2e.js` | Auxiliary send taps; the live send route (OSC WP4b): heard while it moves, not saved or broadcast, refusals |
| `migration-e2e.js` | Supported project compatibility paths; bus numbers on load (OSC WP4b): a 2.6 show numbered in mixer order, numbers kept through a save and reload, a hand-edited file's duplicates and bad numbers renumbered; saves one show in a temporary folder, removed afterwards |
| `absent-device-e2e.js` | Missing hardware stays unbound |
| `ltc-output-e2e.js` | LTC destination binding; saves/restores output map |
| `project-folder-e2e.js` | Project folder/media resolution; creates and moves temp files |
| `session-prefs-e2e.js` | Per-connection locale/meter settings |
| `materialise-skip.js` | Bus materialization; `<port>` |
| `settings-registry-e2e.js` | Settings validation, and the OSC settings never landing in a show; `<port>`, no audio needed |
| `automation-e2e.js` | Volume automation (incl. live edits and Preview from cursor), #78 duck attack/release, #85 Stop All item fades and the `stop-fade-mode` event; `<port>`, writes its own tone |
| `events-e2e.js` | Event system (#84): OSC/HTTP delivery, marker timing, pause/resume/end, test fires, connection carry-over, customActions migration; `<port>`, no audio needed |
| `audit-fixes-e2e.js` | The 2.6.0 RC audit's server fixes: raw-slot cart API and summary.cart, tab-scoped selection, Stop Current Cue, tab-cart runs, cart keys, legacy duck timing and version, customActions migration details, event-only settings, client views; and the RC2 audit's: GO and Up Next under both goContinuesFrom settings, a second Stop Current during a fade, a 2.5 show's carts past slot 16, an RC1 show's duck times; owns its server |
| `credentials-e2e.js` | Credentials in event connections: masking on every path, keeping what you were shown, sealing on disk, another machine's sign-in prompt, 401 handling, API-token limits (no replacing the show or rewiring a cue's events), no inheritance by another show or another show in the same folder, a cue's own credential never following its connection to a new address, sealed values opening nowhere else, pasted copies keeping their own credential, nothing written in plain text without a key; owns three servers |
| `liveplay-plugin-e2e.js` | LivePlay event plugin: play/pause/resume/stop/Up Next, ducking (measured on the meter), master level, bus fader/mute/sends/routing/processing with fades; `<port>`, plays a quiet tone |
| `xair-e2e.js` | X Air plugin against a real mixer: crossfades, cap, mute, sends, FX, routing, recorder refusal; `<port> <mixer ip> [strip A] [strip B]`. Restores everything; never above -20 dB on the two strips; never recalls a snapshot |
| `output-materialise-e2e.js` | Output materialization; `<port>`, skips without a device |
| `device-match-e2e.js` | Device identity; `<port>`, saves/restores output map |
| `transport-fixes-e2e.js` | Transport, manual fades, preview and CORS; `<port>`, creates signals |
| `loop-xfade-e2e.js` | Loop crossfade; `<port>`, creates signals |

These scripts generally assume an unauthenticated test server unless they explicitly manage authentication.

## Suites that start their own server

Each accepts an optional server executable path. Their default points at the Windows Release build; pass `server/build/liveplay-server` for a Ninja build.

| Script | Coverage / affected state |
|---|---|
| `fs-jail-e2e.js` | Configured filesystem roots |
| `boot-config-e2e.js` | Launch configuration |
| `client-session-e2e.js` | Connection tracking and handshake behavior |
| `auth-e2e.js` | Accounts, roles, tokens and restart; temporarily owns users file (`LIVEPLAY_E2E_PORT` overrides port 4573) |
| `users-e2e.js` | Profile pictures and account export/import; runs two servers (`LIVEPLAY_E2E_PORT`, default 4491, and the next port) from a temporary copy of the binary, so it never touches the real users file |
| `user-prefs-e2e.js` | Profiles and restart; temporarily owns users and prefs |
| `server-config-e2e.js` | Stored/effective configuration and lock; the `osc` object (OSC WP4): merged by member, a bad member named by its path, a list refused whole, applied live, and `GET /api/osc/status` admin-only. `[serverExe]`; a release build runs the OSC plugin itself (OSC WP5) and checks it listens where each change says, and that a new lease reaches a client it pings; a build with `-DLIVEPLAY_TEST_SERVICE_PLUGIN=ON` runs the test plugin as `osc` instead and checks what it is handed. Its servers bind 127.0.0.1. Temporarily owns configuration |
| `service-plugins-e2e.js` | Service plugins (OSC WP2): one starts after the control server and is stopped, its thread joined, before it stops; one that fails while being created, started or stopped is logged and the server runs and quits normally. `<port> <testPluginExe> [plainExe]`: the first binary must be built with `-DLIVEPLAY_TEST_SERVICE_PLUGIN=ON` (the OSC plugin first, the test plugin second, stopped in reverse), the optional second without it (checked to start the OSC plugin alone, off). Each run uses a temporary data folder |
| `osc-apiclient-e2e.js` | The API service plugins are given (OSC WP3), driven through the test plugin: its frames equal a WebSocket client's, frame for frame, through a scripted cue run; socketless commands; secrets masked as for an API token with the login off and on; with the login on it acts as an in-memory API token named OSC that the Server tier and the filesystem refuse, `/api/tokens` doesn't list, `users.json` doesn't hold and nobody can revoke; a client's own token per call, revoked at once. `<port> <testPluginExe>`; uses a temporary data folder |
| `osc-net-e2e.js` | The OSC interface's network layer (OSC WP5) in a real server: off by default with no socket bound (checked by binding the port); on, it listens over UDP and TCP; ping, version, connect, disconnect and replyPort; errors and their budget (20 at once, 20 a second); malformed packets; a UDP answer over 8 KiB refused in favour of TCP; TCP with SLIP (with and without the leading END) and a length prefix on one port, split packets, bundles; the allow-list and its roles, never answering a source it refuses; leases; maxClients; a rebind, UDP off, a port that's taken (and the retry), LivePlay's own HTTP port; IPv6 on `::1`; the login, a revoked token and no token in the log (debug on); turned off, and its sockets closed before the control server stops. `<port> <serverExe>`: starts its own server on 127.0.0.1 with a temporary data folder; OSC uses `<port>`+10 to +12, and 4482 (OSC's default) is bound for a moment to prove it is free |
| `osc-commands-e2e.js` | The OSC interface's commands (OSC WP6) over UDP and TCP: an address the map lacks, a cart named without its page, wrong arguments, the addresses later work packages answer, a leaf read and a query answered (OSC WP7), what only LivePlay sends, and a reply sent back to it dropped unanswered; a trigger's release ignored; `ok` only after `/liveplay/alwaysReply`; cue numbers as the show displays them, into groups, and `selected`, `next` and `current`; patterns (D-12): a single-target verb refusing several targets and firing nothing, one command over many targets each once, and the patterns that are refused; the read role (it may read a leaf, not write one); with the login on, acting only after `/liveplay/connect`, as that token; the tunnel, its deny-list and an answer too big for UDP. `<port> <serverExe>`: starts its own server on 127.0.0.1 with a temporary data folder and show; OSC uses `<port>`+10 |
| `osc-parity-e2e.js` | OSC parity (OSC WP6 and WP7), walking `docs-site/public/api/osc.json`: every command address, in each of its forms, sent over OSC and its `covers` request sent over REST or the WebSocket from the same starting state, both succeeding or failing alike and leaving the show, transport, mixer and master alike; every route left to the tunnel sent through `/liveplay/api` and straight to REST (same status, same data); every excluded route refused by the tunnel without a request. Every leaf (WP7), in each of its forms and at each kind of target (a cue by number, uuid, `selected`, `next` and `current`; a bound and an empty cart; a bus by number, role and id; a send; an EQ band; each output; each show setting), read over OSC and worked out from REST alone at that moment, the two equal; every discrete leaf written, answering its value, which REST then holds; a continuous leaf naming WP9 and a read-only one refusing a value; patterns over leaves (each target once for a write, one kind of leaf, 256 values over UDP, an empty cart passed over); and the queries against their routes. An address or route the map gains without a recipe fails it. `<port> <serverExe>`, as `osc-commands-e2e.js` |
| `osc-subscribe-e2e.js` | OSC subscriptions (OSC WP8) over UDP and TCP: `/liveplay/subscribe` answering its pattern and rate, then the snapshot, each value once; a change reaching a subscriber once, within 40 ms of the WebSocket frame that announced it; a playing cue's time values at the rate asked for (10 Hz: 30 in 3 s, 4 Hz: 12, a rate above the server's meterHz at the cap; each ±10 %), and stopping with it; `//` reaching every value and `/liveplay/cuelist/changed`, never a meter or a notification, and `/liveplay/notify/*` the notifications as JSON; the refusals (a meter pattern naming WP10, a pattern reaching nothing, a bad rate, unsubscribing what it hasn't); unsubscribing one pattern and all; `osc.maxPatternsPerClient` live; `/liveplay/bundles` (bundles of at most 1400 bytes) and `/liveplay/booleans` (T and F, pushed and read), reset by `/liveplay/disconnect`; the status's subscriptions, bundles, booleans, watcher, counters and UDP receive buffer; `osc.clientBytesPerSecond` pacing a big snapshot (80 cues); a TCP subscriber that stops reading closed, and one that reads kept; a UDP client's subscriptions ending with its lease (`osc.leaseSeconds` 5); a client logged in with an API token sent nothing more once the token is revoked, and the log saying so without the token. `<port> <serverExe>`, as `osc-commands-e2e.js` |
| `osc-broadcast-e2e.js` | OSC broadcast destinations (OSC WP8), set in `osc.destinations` and applied live: one added is sent what it reaches within one flush (20 ms) of the settings' answer, from the OSC port, then its changes, and the log and `/api/osc/status` say so; one a save left unchanged is sent nothing again; its options (`booleans` tf, `bundles`, `timeHz`: 4 by default, 20 asked); `//` never a notification, a pattern naming them every one; disabled, enabled again, removed; one at a UDP client's address merged into it, a change sent once, and sending for itself when the client's lease ends; a host name (`localhost`, IPv4 first) and one that can't be found; UDP off (sent from a socket of its own) and OSC off and on again. `<port> <serverExe>`, as `osc-commands-e2e.js` |

Run these serially. Read their setup/cleanup code before using a binary directory that contains real installation data.

The OSC suites share two helpers in `lib/`: `osc.js`, an OSC encoder and decoder with both TCP framings (also a command line for sending a message by hand), and `osc-harness.js`, which the suites from OSC WP6 on use to launch a scratch server, call REST and the WebSocket, and keep OSC clients over UDP and TCP.

## Diagnostic probes

Probes print measurements for investigation; their results depend on hardware and workload.

| Script | Arguments |
|---|---|
| `control-latency-probe.js` | `<port> [eventsPerSec] [seconds]` |
| `latency-probe.js` | `<port> <wavPath> [maxItems] [soakSeconds]` |
| `ui-churn-probe.js` | `<port> <wavPath> [editsPerSec] [seconds] [items]` |
| `seam-bisect.js` | `<port> <wavPath> [repeats]` |
| `save-churn.js` | `<port> <wavPath> <projectDir> <serverLog>` |

For deterministic C++ checks, see the [CTest instructions](../../../docs/DEVELOPMENT.md#checks). Protocol contracts live in the [API reference](https://tdoukinitsas.github.io/liveplay/api/), not this test guide.

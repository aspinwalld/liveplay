# OSC control and feedback

> **Status: approved plan, revision 2 (2026-12-01).** Planning document; nothing here is implemented.
> Target release: **LivePlay 2.7.0**. All design questions are decided (see the Decisions log); deferred work is
> listed at the end.

LivePlay can be driven and observed over Open Sound Control: lighting desks, audio consoles, TouchOSC-style
surfaces, Companion and show-control software can fire cues, move faders, read state and receive changes as they
happen, without speaking HTTP or WebSocket.

The implementation guide for whoever builds it is [OSC_DEV_GUIDE.md](OSC_DEV_GUIDE.md).

## Goals

| Goal | Meaning |
|---|---|
| Parity with the API | Everything an **API token** can do or read through REST and WebSocket, OSC can too (D-02). Each catalog entry is a curated address, reachable through the JSON tunnel, or excluded with a stated reason; a check fails the build otherwise (D-16). |
| Feedback | Any value can be read; any value can be subscribed to; changes are pushed. |
| Granular subscriptions | Clients subscribe to OSC address patterns, including `*`, `[]`, `{}` and `//`. |
| Broadcast-all | For clients that can't subscribe, LivePlay pushes a configured subset to configured destinations. |
| Familiar | Conventions taken from QLab, consoles and lighting desks where they fit LivePlay, each with its source. |
| Safe | No effect on the audio path; nothing on by default; refuses rather than guesses. |

### Non-goals

- Replacing REST/WebSocket or the Companion module. OSC is a parallel door to the same API.
- Accounts, tokens, server configuration, the filesystem, uploads and archives over OSC (D-02).
- OSC *output from cues*: that already exists as the `osc` and `xair` event plugins and is unchanged.
- Timetag scheduling (bundles run immediately in v1), DNS-SD advertising, OSCQuery.

## Architecture

LivePlay's existing plugins are *event plugins*: compiled-in classes that a cue fires outbound
(`docs/EVENT_PLUGINS.md`). They cannot host an inbound, stateful interface: no boot lifecycle, no way to observe
state, and a `Host` of ~15 verbs against ~200 API entries. OSC is therefore a new kind of plugin, a **service
plugin** (D-01): it starts with the server, runs its own threads, and its **only** handle on LivePlay is an
`ApiClient` that speaks the public API contract.

```
                      ┌──────────────────────────── liveplay-server process ────────────────────────────┐
 OSC clients          │                                                                                  │
 (UDP/TCP 4482)       │  OSC service plugin (server/src/plugins/osc/)      ControlServer (Crow)           │
 ────────────────────►│  ┌───────────────────────────────┐   REST over     ┌──────────────────────────┐  │
 TouchOSC, consoles,  │  │ net I/O thread (asio)          │   loopback      │ AuthGuard (auth, token   │  │
 Eos, QLab, scripts   │  │  UDP + TCP (SLIP | len-prefix) │ ──────────────► │ limits, secret masking)  │  │
 ◄────────────────────│  │ dispatcher: address map,       │                 │ route handlers           │  │
 replies, pushes,     │  │  patterns, coalescing          │ ◄────────────── │ WS commands              │  │
 broadcast-all        │  │ state model: frames → leaves   │  frames via a   │ broadcast_loop,          │  │
                      │  │ outbound: per-client queues    │  VIRTUAL SESSION│ broadcast_doc_patch      │  │
                      │  └──────────────┬────────────────┘  (same frames,  └────────────┬─────────────┘  │
                      │                 │ ApiClient only    same masking)               │                │
                      │                 ▼                                               ▼                │
                      │        (no core headers)                       ProjectState ── AudioEngine       │
                      │                                                                 render thread    │
                      └──────────────────────────────────────────────────────────────────────────────────┘
```

- **Through the front door.** Commands are REST requests over loopback (cpp-httplib, already a dependency), so
  `AuthGuard`'s auth checks, API-token limits and secret masking apply unchanged. (Crow's in-process
  `handle_full()` skips middleware and is not used.)
- **Feedback from the same frames clients get.** A *virtual session* registered with `ControlServer` receives
  exactly the frames a WebSocket session receives (`playback_snapshot`, `meters`, `cue_state`, `doc_patch`),
  with the same masking and auth re-checks, without a socket (D-17). The plugin's state model turns them into
  per-address values, the way the Companion module does.
- **Isolation by construction.** The plugin's CMake target may not include `liveplay/core/*` or
  `liveplay/audio/*`; it sees only the `ApiClient` interface. A future out-of-process build (sidecar) can supply a
  network `ApiClient` without changing plugin code.

### Core changes this requires

| Change | Why |
|---|---|
| Service-plugin interface, registry and start/stop in `main.cpp` | No lifecycle exists for long-running plugins |
| `ApiClient` (loopback REST + virtual session) | The plugin's only window onto LivePlay |
| Virtual sessions in `ControlServer` | Frames without a socket; callback only enqueues (it runs under `ws_mutex`) |
| WS command entry without a `crow::websocket::connection` | `set_next_item` etc. exist only as WS commands |
| An in-memory **service principal** in `UserStore` (API-token kind, never persisted) | The plugin authenticates as an automation credential |
| `ServerConfig`: a structured kind and live-apply for the `osc` object | Today every field is restart-only and scalar (D-20) |
| Settings > OSC pane (server tier, admin) | Ports, allow-list, destinations, status |
| `POST /api/buses/<id>/send` (live, unsaved, like `/pan`) | Send faders must be heard while they move; today only a saving `PATCH` of the whole `sends` list exists (D-23) |
| A **bus `number`** saved in the show, shown on the strip, exposed and editable through REST | Stable numeric addresses for buses (D-26) |

No change to the audio engine or the render thread. The project file gains one **additive** field (`number` on
each ordinary bus, D-26); LivePlay 2.6 ignores it.

## Prior art and what was adopted

Verified against vendor documents on 2026-11-30 (details and sources: `_discovery-notes.md` §6c).

| Convention | Source | Adopted as |
|---|---|---|
| Read a value by sending its address with no arguments | QLab, X32 | All state leaves (D-07) |
| Value comes back on the same address | X32, Resolume | Feedback for every leaf, so TouchOSC widgets follow (D-07) |
| `/reply/<address>` + JSON `{address, status, data}` | QLab | Structured reads, tunnel results and errors (D-07) |
| `/cue/{number}` and `/cue_id/{id}` split; `selected` shortcut | QLab | `/liveplay/cue/<n.n>/…`, `/liveplay/cue_id/<uuid>/…` (D-06) |
| `/toggle`, `/+ delta`, `/- delta` | QLab | Booleans and gains |
| Namespace root, separate output root | Eos (`/eos/…`, `/eos/out/…`) | Root adopted; output root rejected for same-address feedback (D-05) |
| `/eos/ping` → `/eos/out/ping` echoing args | Eos | `/liveplay/ping` → `/liveplay/pong` |
| Button edge: 1.0 = press, 0.0 = release | Eos, grandMA3 | Trigger rule: fire on press, ignore release (D-22) |
| Subscription lease, renew or lose it | X32 (`/subscribe`, 10 s) | UDP lease, 30 s, renewed by any message (D-09) |
| Idle UDP timeout, any message keeps alive; TCP no timeout | QLab (61 s) | Same idea (D-09) |
| Push to configured destinations, per-destination enable | grandMA3, disguise, Resolume | Broadcast-all (D-11) |
| Output queued and sent once per frame | disguise | Per-client coalescing and flush (D-10) |
| Keyed string argument changes meaning (`"a" 320`) | Resolume | Keyed parameters on triggers (`,sf fade 2.5`) (D-22) |
| Optional prefix filtering | grandMA3 | Rejected: one fixed root (D-05) |
| Normalized 0..1 faders | X32, Resolume, TouchOSC | Parallel `/fader` on the desktop's own travel (D-08) |
| Little-endian floats inside OSC blobs | X32 meters | **Rejected**: every value big-endian, per the spec |
| Passcode with View/Control levels | QLab | Rejected for API tokens + allow-list roles (D-13) |
| OSC 1.1 SLIP for TCP; 1.0 length-prefix | OSC 1.1, QLab; Eos default | Both, detected per connection (D-04) |
| OSC 1.1 `//` multi-level wildcard; `T F N I t` required | OSC 1.1 | Supported (D-12) |

## Transport and connections

| | |
|---|---|
| Port | **4482**, UDP and TCP, beside 4480 (HTTP/WS) and 4481 (discovery). User-definable (D-18). |
| Interface | The server's `--bind` address by default; user-definable. |
| UDP | One message or bundle per datagram. A UDP client is identified by source `ip:port`. |
| TCP | Framing detected from the first byte: `0xC0` → SLIP double-END (OSC 1.1), `0x00` → int32 length prefix (OSC 1.0), `/` or `#` → SLIP from a sender that only ends packets with END. One client per connection. Use TCP for large replies (cue lists, the tunnel). |
| Replies (UDP) | To the packet's source `ip:port`, unless the client sets `/liveplay/replyPort ,i <port>`. |
| Replies (TCP) | On the same connection. |
| Broadcast-all | To each configured `host:port` (unicast or a broadcast address), UDP. |
| Default | **Off.** An administrator enables OSC in Settings > OSC. |

## Address space

### Principles

1. Everything is under **`/liveplay/`** (D-05). No version in the address; compatibility is additive.
2. **Nouns are state, verbs are actions.** `/liveplay/bus/master/gain` is a value; `/liveplay/cue/2.35/play` is an
   action.
3. **State leaves:** no arguments reads; one argument writes; the value always comes back on the same address.
4. **Triggers** (actions) fire on no argument, `I`, `T`, or a non-zero number; a lone `0`/`F` is a button release
   and is ignored (D-22). Parameters are keyed strings: `/liveplay/stop_all ,sf fade 2.5`.
5. **Units are the API's**: dB, seconds, Hz, ms only where the API uses ms for DSP time constants. A parallel
   `/fader` leaf takes 0..1 on the desktop fader's travel (D-08).
6. **Item numbers are what the operator reads on screen**, dotted: `2,35` on screen is `/liveplay/cue/2.35/…`
   (D-06). Address parts never contain `,` (forbidden by OSC 1.0).
7. **One spelling per thing per addressing scheme**, so the parity check can verify it. The schemes are fixed and
   few: on-screen numbers, ids (`cue_id`, `bus_id`), raw cart slots, and role/shortcut words. No other aliases,
   except where the API itself has two routes for one thing.

### Identifiers

| Placeholder | Meaning |
|---|---|
| `<cue>` | `<n.n…>` on-screen index path (honours the show's `indexDisplayStart`), or `selected`, `next` (Up Next, armed or derived), `current` (most recently fired cue still sounding, as Stop Current uses) |
| `/liveplay/cue_id/<uuid>/…` | Every `/liveplay/cue/<cue>/…` address, by item uuid |
| Cart forms | `/liveplay/cart/<p.c>/…` (page and cart as the wall shows them, 1-based); `/liveplay/cart/page/<p>/<c>/…` (same, fixed depth, so `/liveplay/cart/page/2/*/stop` stops page 2); `/liveplay/cart/slot/<slot>/…` (the API's raw slot 0..6399, stable across page reorders). A bare integer, `/liveplay/cart/5`, is an error that names the three forms (D-24) |
| `<bus>` | The bus **number** (`1`, `2`, …; D-26), or `master` / `preview`, which always mean the buses **holding those roles** (roles can move) |
| `/liveplay/bus_id/<id>/…` | Every `/liveplay/bus/<bus>/…` address, by bus id (for software clients) |
| `<band>`, `<out>`, `<lane>` | EQ band 1..32, master output channel and bus meter lane, 1-based as on screen (D-25) |

### Representative map

Not every address; the full list is the parity matrix in the dev guide.

**System and session**

| Address | Args | Notes |
|---|---|---|
| `/liveplay/ping` | any | → `/liveplay/pong` with the same args |
| `/liveplay/version` | — | `,s` |
| `/liveplay/connect` | `,s` API token | Required when LivePlay login is on (D-13) → reply `ok` / `denied` |
| `/liveplay/disconnect` | — | Drops subscriptions and identity |
| `/liveplay/subscribe` | `,s` pattern [`,i` hz] | Snapshot of every match, then changes (D-10) |
| `/liveplay/unsubscribe` | [`,s` pattern] | No argument: all |
| `/liveplay/replyPort` | `,i` port | UDP replies and pushes to this port |
| `/liveplay/alwaysReply` | `,i` 0/1 | `ok` replies too (D-19) |
| `/liveplay/api` | `,ss[s]` method path [json] | JSON tunnel to the REST API (D-03) |
| `/liveplay/state` | — | `/liveplay/reply/state` JSON (the control-surface summary) |

**Transport**

| Address | Args | Notes |
|---|---|---|
| `/liveplay/go` | trigger | GO (armed, else derived next) |
| `/liveplay/stop_all` | trigger, keyed `fade` | `/liveplay/stop_all/cut` cuts |
| `/liveplay/stop_current` | trigger, keyed `fade` | |
| `/liveplay/panic` | trigger | |
| `/liveplay/pause_toggle` | trigger | |
| `/liveplay/select/next`, `/previous` | trigger | `/liveplay/select/step ,i delta` |
| `/liveplay/next/{id,number,name,source}` | read | Up Next; `/liveplay/next/clear` trigger |
| `/liveplay/selection/{id,number,name}` | read | `/liveplay/selection/clear` trigger |
| `/liveplay/advance/{pending,from,due}` | read | Sequencer waiting between cues |
| `/liveplay/showmode` | `,i` | `/toggle` |

**Cues** (`/liveplay/cue/<cue>/…`, mirrored under `/liveplay/cue_id/<uuid>/…`)

| Address | Args | Notes |
|---|---|---|
| `…/play`, `…/pause`, `…/resume`, `…/arm`, `…/select`, `…/preview` | trigger | `play` follows trigger behaviour (groups, toggles) |
| `…/stop` | trigger, keyed `fade` | `…/stop/cut` |
| `…/seek` | `,f` s | Value address: `0` is a valid position |
| `…/name`, `…/color` | `,s` | Writable |
| `…/volume` | `,f` dB | Saved item volume (stored linear) |
| `…/gain` | `,f` dB | Live level of the playing cue, not saved; write-only (nothing reports it, D-31) |
| `…/transport` | read `,s` | `stopped` `playing` `fading_in` `fading_out` `paused` |
| `…/playing`, `…/paused`, `…/armed`, `…/selected` | read `,i` | 0/1 for LEDs |
| `…/elapsed`, `…/remaining`, `…/duration` | read `,f` s | Time class (D-10) |
| `…/elapsed/text`, `…/remaining/text` | read `,s` | `"01:23.4"` / `"-01:23.4"`; `h:mm:ss` from an hour; sent only when the text changes (D-27) |
| `…/progress` | read `,f` | 0..1 |
| `…/number`, `…/id`, `…/type` | read `,s` | |
| `/liveplay/cuelist` | — | `/liveplay/reply/cuelist` JSON; `/liveplay/cuelist/changed` is pushed on edits |

**Carts** (any of the three cart forms): the cue addresses above except `arm`, `select`, `armed`, `selected` and
`number`, which belong to the playlist (D-31). Plus `…/bind ,s <cue number or uuid>` and `…/clear`;
`/liveplay/cart/pages` JSON. Examples: `/liveplay/cart/2.5/play`, `/liveplay/cart/page/2/5/play`,
`/liveplay/cart/slot/68/play` (the same cart when page 2's block starts at 64).

**Master and preview**

| Address | Args | Notes |
|---|---|---|
| `/liveplay/master/gain` | `,f` dB | `/gain/+`, `/gain/-` deltas |
| `/liveplay/master/fader` | `,f` 0..1 | |
| `/liveplay/master/limiter` | `,i` | `/toggle` |
| `/liveplay/master/ceiling` | `,f` dB | Write-only: the API has no read for the live ceiling (D-31) |
| `/liveplay/master/channel/<out>/trim` | `,f` dB | Hardware output trim, output 1 = API channel 0 (D-25) |
| `/liveplay/preview/{active,id,number}` | read | `/liveplay/preview/stop`, `/liveplay/preview/mono ,i` |

**Buses** (`/liveplay/bus/<bus>/…`: `/liveplay/bus/3/gain`, `/liveplay/bus/master/mute`; mirrored under
`/liveplay/bus_id/<id>/…`)

| Address | Args | Notes |
|---|---|---|
| `…/number` | `,i` | Writable (renumber; must be unique) |
| `…/gain`, `…/fader` | `,f` dB / 0..1 | Live while moving, saved when still (D-15) |
| `…/mute`, `…/pfl` | `,i` | `/toggle`; `/liveplay/pfl/clear` |
| `…/pan` | `,f` −1..1 | |
| `…/name`, `…/color` | `,s` | |
| `…/output/type`, `…/output/target` | `,s` | `bus` / `output` / `none` |
| `…/send/<dest>/level`, `…/fader`, `…/tap` | `,f` dB / 0..1 / `,s` pre/post | `<dest>` is a bus number or `master`/`preview`; live while moving via the new send route (D-23) |
| `…/dsp/eq/enabled`, `…/dsp/eq/<band>/{on,freq,gain,q,type,slope}` | per field | |
| `…/dsp/hpf/{freq,q}`, `…/dsp/lpf/{freq,q}` | `,f` | |
| `…/dsp/dynamics/enabled`, `…/dsp/gate/{on,threshold,ratio,range,attack,hold,release}` | per field | |
| `…/dsp/comp/{on,threshold,ratio,makeup,attack,knee,release}` | per field | |
| `…/dsp/width/{width,bassMonoHz,bassMonoQ}` | `,f` | |
| `/liveplay/buses` | — | JSON list |

**Meters** (explicit opt-in only, D-10)

| Address | Args | Notes |
|---|---|---|
| `/liveplay/meter/bus/<bus>/{peak,rms,peak_max,true_peak,lufs_m,lufs_s,gate_gr,comp_gr,correlation}` | `,f` | dB (LUFS for loudness); `/liveplay/meter/bus/<bus>/peak/norm` 0..1 on the −60..0 scale |
| `/liveplay/meter/bus/<bus>/lane/<lane>/{peak,rms,peak_max,true_peak,lufs_m,lufs_s}` | `,f` | Per lane |
| `/liveplay/meter/master/<out>/{peak,rms,peak_max,true_peak,lufs_m,lufs_s,gr}` | `,f` | Master channels; `gr` is limiter gain reduction |
| `/liveplay/meter/cue/<cue>/peak` | `,f` | |

**Project and system**

| Address | Args | Notes |
|---|---|---|
| `/liveplay/project/{name,open,loading,progress}` | read | |
| `/liveplay/project/load` | `,s` path | Server path |
| `/liveplay/project/save` | trigger | |
| `/liveplay/project/save_as` | `,s` path | Server path (D-31) |
| `/liveplay/project/close` | trigger | |
| `/liveplay/project/setting/<key>` | value | Any registered show setting |
| `/liveplay/tabs` | — | JSON; `/liveplay/tabs/changed` pushed |
| `/liveplay/engine/stats` | — | JSON |
| `/liveplay/notify/<op>` | push `,s` json | Every `doc_patch` operation, for software clients |

## Semantics

### Reading

```
→ /liveplay/bus/master/gain
← /liveplay/bus/master/gain        ,f  -6.0

→ /liveplay/cue/2.35/remaining
← /liveplay/cue/2.35/remaining     ,f  83.4

→ /liveplay/cuelist                                    (TCP: may be large)
← /liveplay/reply/cuelist          ,s  {"address":"/liveplay/cuelist","status":"ok","data":[{"number":"1","id":"…","name":"Walk-in","type":"group",…}]}
```

A read of an address that matches nothing, or a cue number with no item, answers an error (below).

### Writing and triggering

```
→ /liveplay/bus/3/fader            ,f  0.75            (= -6 dB on the desktop's travel)
← /liveplay/bus/3/fader            ,f  0.75            (pushed to every subscriber of that address)
← /liveplay/bus/3/gain             ,f  -6.0

→ /liveplay/go                     ,f  1.0             (TouchOSC button press: fires)
→ /liveplay/go                     ,f  0.0             (release: ignored)
→ /liveplay/stop_all               ,sf fade 2.5        (keyed parameter)
→ /liveplay/cue/*/stop                                 (pattern: stops every matching item)
→ /liveplay/cue/*/play                                 (refused: matches more than one target, D-12)
← /liveplay/reply/cue/*/play ,s {"address":"/liveplay/cue/*/play","status":"error","data":{"message":"play matches 214 items; address one"}}
```

### Replies and errors (D-19)

- Errors (unknown address, wrong type, refused, the API's own error) are **always** answered to allowed clients:
  `/liveplay/reply/<the address after /liveplay/> ,s {"address","status":"error","data":{"message"}}`, so
  `/liveplay/cue/*/play` is answered on `/liveplay/reply/cue/*/play` (an address outside `/liveplay/` is appended
  whole). Rate-limited per client; logged once per address.
- `ok` replies are sent only after `/liveplay/alwaysReply ,i 1`, or for structured reads and the tunnel.
- A client that isn't allowed is never answered (no reflection off spoofed UDP).

### Subscriptions (D-09, D-10)

```
→ /liveplay/subscribe              ,s  /liveplay/cue/current/{name,remaining}
← /liveplay/cue/current/name       ,s  "Act 2 music"       (snapshot of every match)
← /liveplay/cue/current/remaining  ,f  83.4
← /liveplay/cue/current/remaining  ,f  83.3                (time class: 10 Hz by default)
→ /liveplay/ping                                          (any message renews the lease)
← /liveplay/pong
```

| Class | What | Delivery |
|---|---|---|
| State | Everything not below | On change; latest value wins per address; flushed at most every 20 ms |
| Time | `elapsed`, `remaining`, `progress`, `advance/due` | Default 10 Hz, at most the server's `meterHz` |
| Meter | `/liveplay/meter/…` | **Only when the pattern names `/liveplay/meter/…`**; `*` or `//` at a higher level never selects them. Default 10 Hz, at most `meterHz` |

- UDP subscriptions expire **30 s** after the client's last message of any kind; TCP ones last as long as the
  connection. Expiry is logged.
- Patterns use OSC 1.0 rules plus OSC 1.1 `//`. A subscription matches the *current* address space and follows
  it: a cue added later that matches is included.
- Caps (configurable): 32 clients, 256 patterns per client, an outbound byte budget per client. A slow TCP client
  is disconnected rather than allowed to queue without bound; UDP never blocks.
- Bundles: off by default; `/liveplay/bundles ,i 1` packs each flush into bundles kept under the UDP MTU.

### Broadcast-all (D-11)

An administrator lists destinations in Settings > OSC. Each is a subscription that never expires:

| Field | Default |
|---|---|
| `host`, `port` | — |
| `enabled` | true |
| `patterns` | `["//"]` (all state and time; meters excluded unless named) |
| `timeHz` | 4 |
| `meterHz` | 10 (only if a pattern names meters) |
| `booleans` | `int` (0/1) or `tf` |
| `bundles` | false |

Destinations and client subscriptions coexist: a destination that is also a subscribing client receives each
change once.

### Values (D-08)

| Kind | In | Out |
|---|---|---|
| Level | `,f` dB (the API's unit); `/fader` `,f` 0..1 where `pos = (dB + 60) / 72` (desktop travel: linear dB −60..+12, `0` = off) | Both leaves are pushed |
| Boolean | `T`/`F`, `i`/`f` (0 false), strings `true`/`false`/`on`/`off` | `,i` 0/1 (`T`/`F` per destination or client) |
| Enum | `,s` value as the API spells it | `,s`, plus 0/1 leaves for states operators light up |
| Time | `,f` seconds | `,f` seconds, plus `…/text` `,s` for label widgets (D-27) |
| Structured | `,s` JSON (tunnel) | `,s` JSON in `/liveplay/reply/…` and `/liveplay/notify/…` |

Every number on the wire is big-endian, as OSC requires, blobs included.

## Security (D-13)

| Situation | Who is admitted |
|---|---|
| OSC disabled (default) | Nobody; no socket is open |
| OSC enabled | Only addresses in the CIDR allow-list; each entry is **Control** or **Read-only** (reads and subscriptions). An empty list admits only this computer (loopback); Settings offers the server's subnet as a one-click entry (D-29) |
| LivePlay login off (default posture) | Allowed clients act as an operator, as REST does today |
| LivePlay login on | A client must `/liveplay/connect ,s <API token>` first (API tokens only, not a person's session token, D-28); its commands run as that token, which LivePlay can revoke |

- Whatever the login posture, the tunnel refuses every route API tokens may not reach (D-02): the plugin
  enforces the list itself, because with login off the server's guard admits everything.
- UDP source addresses can be spoofed; the allow-list limits who is answered, not who can send. Use TCP or a
  closed network for anything sensitive. Tokens travel in clear, as they do over HTTP today.
- Settings > OSC is administrator-only and honours `--lock-server-config`.

## Real-time safety and performance

- OSC never runs on the render thread or a device callback. Its threads: one network I/O thread, one dispatcher,
  one flush timer.
- The real risk is indirect: the render thread takes the engine mutex twice per block, and every control call
  takes it too. So the plugin **coalesces input**: continuous controls (gains, faders, pan, DSP) keep only the
  latest value per target and apply it at most every 20 ms through the strip-only live routes, then save once,
  250 ms after the control comes to rest. That is the desktop fader's own pattern (D-15). A 1 kHz fader flood
  costs the engine what a mouse drag costs.
- The virtual-session callback only enqueues (it runs under `ControlServer`'s `ws_mutex`); queues are bounded
  and drop the oldest state update, never an edge.
- Meter values come from the broadcast loop's frame, never from the engine: engine meter reads consume peaks.
- Measured, not assumed: the acceptance tests drive floods and read `GET /api/engine/stats`
  (`mutexWaitUsMax`, `underruns`, `discontinuities`).

## Versioning and compatibility

- `/liveplay/version` reports the LivePlay version. The OSC address space follows the plugin rules in
  `EVENT_PLUGINS.md` §8: addresses, argument types and enum spellings are never renamed or removed once released;
  meaning changes only by adding an address.
- Deprecated addresses keep working for at least one minor release and are listed in the release notes.
- Unknown addresses are errors, not silently ignored, so a client learns of a typo.

## Relationship to other interfaces

- **REST/WebSocket** remain the primary API; OSC is built on them and cannot do more than an API token.
- **Companion module**: unaffected. It keeps using REST/WebSocket (richer: variables, presets). Companion users
  without the module can use Companion's generic OSC module against these addresses.
- **Event plugins** (`osc`, `xair`): unaffected; they send OSC from cues, this receives it.

## Decisions log

| ID | Decision | Options considered | Rationale | Date |
|---|---|---|---|---|
| D-00 | Plan against `main` at `v2.6.0` (`13eca7a`); target **2.7.0** | main/2.7.0; a 2.6.x patch; another branch | 2.6.0 shipped 2026-11-28; no 2.7 branch yet; a new interface is a minor release | 2026-11-30 |
| D-01 | **In-process service plugin** whose only handle is an `ApiClient` (no core headers) | service plugin; sidecar process; core module; extend event-plugin `Host` | Event plugins can't host it; through-the-front-door parity without shipping a second binary; a sidecar stays possible behind the same interface | 2026-11-30 |
| D-02 | Parity = **what an API token can reach**; admin, filesystem and person-only routes excluded with reasons | API-token reach; full behind admin credential; show control only | Reuses the threat model the server already enforces (`api_token_forbidden`) | 2026-11-30 |
| D-03 | **Curated addresses + JSON tunnel** (`/liveplay/api`); bus DSP is curated | curated + tunnel; curated for everything; curated only | Surfaces get typed addresses; the long tail stays reachable; user asked for DSP to be curated | 2026-11-30 |
| D-04 | **UDP + TCP on one port, TCP framing detected** from the first byte | auto-detect; SLIP only; UDP only | Serves OSC 1.1/QLab (SLIP) and Eos's default (1.0 length-prefix) with no setting | 2026-11-30 |
| D-05 | Root **`/liveplay/…` always**; no version in addresses | fixed root; configurable prefix; bare | Self-identifying on shared networks and routers; one spelling to verify | 2026-11-30 |
| D-06 | **On-screen dotted numbers** (`/liveplay/cue/2.35/…`), `/liveplay/cue_id/<uuid>/…`, shortcuts | on-screen dotted; API zero-based dotted; path segments | Operators address what they read; one address part so patterns match any depth | 2026-11-30 |
| D-07 | **No args reads; feedback on the same address; JSON in `/liveplay/reply/…`** for structure and errors | same address + JSON; separate output root; JSON everywhere | TouchOSC-style widgets follow; software clients still get structure | 2026-11-30 |
| D-08 | **dB + parallel 0..1 `/fader`** on the desktop's travel; booleans out as int; enums as strings + 0/1 leaves; seconds | dB + fader; dB only; normalized only | Exact for software, natural for surfaces; matches what operators see | 2026-11-30 |
| D-09 | **UDP lease 30 s, any message renews**; TCP = connection lifetime; ping/pong | 30 s any-message; X32 10 s explicit; no lease | Dead UDP clients clean themselves up without chatty renewals | 2026-11-30 |
| D-10 | **Snapshot on subscribe; state / time / meter classes**; meters only when named | snapshot + classes; no snapshot; one rate | Simple clients; a wildcard can't flood a phone with meters | 2026-11-30 |
| D-11 | **Broadcast-all is a server setting**; default all state + times at 4 Hz, no meters | server; show; both | Destinations are venue gear, like ports and security | 2026-11-30 |
| D-12 | Patterns everywhere, but **a go/play/arm/preview/load matching more than one target is refused** | refuse multi-fire; full matching; subscriptions only | First answer was full matching; revised the same day after review: with dotted numbers `*` also matches groups and their children (double fires), and order-dependent ducking makes the result unpredictable | 2026-11-30 |
| D-13 | **Off by default; CIDR allow-list (Control / Read-only); API token via `/liveplay/connect` when login is on** | allow-list + tokens; QLab passcode; allow-list only | One credential system; login on means login on, for OSC too | 2026-11-30 |
| D-14 | **v1 = everything decided, meters included**, plus Settings > OSC. Later: analyser spectrum, DNS-SD, timetags, OSC clients in `/api/clients` | all; without meters; control then feedback | Feedback is the point; the meter frame already exists | 2026-11-30 |
| D-15 | Continuous controls use the **desktop's live + settle pattern** (live strip-only route, then one save 250 ms after rest) | (from the code, not a choice) | A save per message copies the whole document and broadcasts every bus (`bus_gain`) | 2026-11-30 |
| D-16 | **`osc.json` map + `check-osc-map.mjs` + CI job**; a server test ties the dispatch table to the map | map + check + CI; by hand; field in `reference.json` | Parity can't drift silently; CI runs no checks today | 2026-11-30 |
| D-17 | **`ApiClient` with a virtual session** for frames; REST over loopback for commands | virtual session; loopback WS client; poll summary | No new dependency or socket; same frames and masking as any client | 2026-11-30 |
| D-18 | **Port 4482** UDP+TCP, reply to sender, `/liveplay/replyPort`; **port, interface and reply routing user-definable** | 4482 reply-to-sender; fixed out port; QLab's ports | Free, beside LivePlay's ports; user required it to be settable | 2026-11-30 |
| D-19 | **Errors always (to allowed clients); `ok` on request**; never answer non-allowed IPs | errors always; QLab silent; reply to everything | Typos are visible; no reflection; quiet for surfaces | 2026-11-30 |
| D-20 | **Server tier `osc` object in `liveplay.json`, applied live**, lock honoured | live server tier; restart; plugin's own file | Adding an iPad mid-show must not restart the audio server | 2026-11-30 |
| D-21 | **No deference to legacy or to X Air/X32**: each convention judged on fit | (user direction) | "We want this to make the most sense, not really caring for legacy" | 2026-11-30 |
| D-22 | **Trigger rule**: fire on no-arg/`I`/`T`/non-zero, ignore lone `0`/`F`; parameters as keyed strings | (derived from Eos/grandMA3 button edges; confirmed) | TouchOSC and Eos buttons send 1 on press and 0 on release; a numeric fade argument would turn a press into a 1 s fade | 2026-11-30 |
| D-23 | **Add a live send route** `POST /api/buses/<id>/send {id, levelDb}` (core) | live route; settle-only sends; PATCH every 20 ms | Engine already supports it (`Host::set_bus_live`); a send fader must be heard while it moves | 2026-11-30 |
| D-24 | **Cart forms**: dotted `/liveplay/cart/<p.c>/…`, segmented `/liveplay/cart/page/<p>/<c>/…`, raw `/liveplay/cart/slot/<slot>/…`; bare integer is an error | three forms; `page/<p>/cart/<c>`; `/liveplay/page/<p>/cart/<c>` | User asked for an explicit segmented form beside the dotted one; fixed depth lets `page/2/*` select a page; a bare number is ambiguous between slot and position | 2026-11-30 |
| D-25 | **On-screen 1-based numbering** for cart page/position, EQ bands and master output channels; raw slots stay the API's | on-screen; API zero-based; mixed | Consistent with D-06 and the mixer UI (EQ bands are labelled from 1). EQ/output numbering was not contested when carts were discussed and is taken as agreed | 2026-11-30 |
| D-26 | **Each ordinary bus gets a stable `number`** saved in the show (lowest free on creation, operator-editable, unique, shown on the strip; existing shows numbered in mixer order on first load). `master`/`preview` address the role holders; `/liveplay/bus_id/<id>` kept | stable lowest-free; stable never reused; positional | User asked for numeric bus ids with master and preview fixed; stable numbers survive reorders, so layouts don't break | 2026-11-30 |
| D-27 | **Time text leaves** `…/elapsed/text`, `…/remaining/text` | text leaves; seconds only; current/next only | Label widgets can't format numbers | 2026-11-30 |
| D-28 | **`/liveplay/connect` takes API tokens only** | API tokens; any session token | "Same as an API token" (D-02) holds literally | 2026-11-30 |
| D-29 | **Empty allow-list admits loopback only**; Settings offers the server's subnet | (provisional default, accepted) | Enabling OSC never opens it to the network by accident | 2026-11-30 |
| D-30 | **Docs in `docs/osc/`**, linked from `docs/README.md` when approved | `docs/osc/`; flat `docs/OSC_*.md` | User's requested location | 2026-11-30 |
| D-31 | **Refinements found while writing `osc.json` (WP0), for review:** `/liveplay/project/save_as ,s path` beside a plain `save` trigger; `/liveplay/master/ceiling` and `/liveplay/cue/<cue>/gain` are write-only; carts drop `arm`, `select`, `armed`, `selected`, `number`; placeholders `<slot>`, `<out>`, `<lane>` replace the shared `<n>`; analyser entries are `deferred` | as listed; keep "trigger or `,s` path"; read back the last value OSC wrote | Under the trigger rule (D-22) a string argument fires a trigger, so a path can't ride on `save`. The API has no read for the live ceiling or a playing cue's gain, and echoing OSC's own last write would show a value nobody measured. The cart wall is outside the playlist's selection and Up Next. One placeholder per meaning lets the check and the dispatcher validate each | 2026-12-01 |
| D-32 | **No GitHub CI during the OSC work; everything is tested locally and pushed once at the end**, when the CI job is added and CI runs (amends D-16's "CI job") | local, CI at the end; CI on every WP PR | User's choice. Every check runs on the dev machine, and audio-dependent checks run better there than on CI runners. macOS is the gap: it builds first in CI at the end, so the OSC code stays portable C++/asio and Linux is checked in WSL | 2026-12-01 |
| D-33 | **Choices made while building the `ApiClient` (WP3), for review:** the virtual session always gets the copy masked for an API token, even with the login off; loopback requests go to the server's bind address when it is bound to one interface (127.0.0.1 only for a wildcard bind); socketless commands that set something about one connection (`set_locale`, `set_meter_hz`, `set_view`, `set_analyser`) are refused | as listed; the anonymous copy while the login is off; always 127.0.0.1 | What the session receives goes on to OSC devices, often by UDP to several, and the plugin needs no header value. A server started with `--bind 192.168.1.5` doesn't answer on 127.0.0.1. Those four commands would otherwise answer nothing and change nothing | 2026-12-01 |
| D-34 | **Choices made while building the configuration (WP4), for review:** `GET /api/server/config` lists `osc` under a new `objects` array, apart from `fields`; a PATCH merges it member by member, drops a bad member by its path, and refuses a list whole; an allow-list entry needs an explicit `role`, and a CIDR with address bits past its prefix is refused rather than masked; ranges the guide left open: `maxPatternsPerClient` 1..4096, `clientBytesPerSecond` 16384..67108864, destination `timeHz`/`meterHz` 1..120, at most 256 allow entries, 64 destinations and 64 patterns each; a setting the plugin refuses stays stored (reported in `notAppliedLive`), not rolled back; `GET /api/osc/status` answers `{state, error, enabled, status}` | as listed; `osc` inside `fields`; replace the whole object on PATCH; a default role; mask the host bits; roll back a refused setting | Every desktop up to 2.6 draws each `fields` entry as one input, so an object there would be a broken box. Merging and dropping by member are the flat keys' rules one level down, and a list cut down to its good entries would delete the entry being edited. A role is a security choice with no safe default, and `192.168.1.5/24` could mean the host or the subnet. The open ranges are wide enough for any real rig and narrow enough to catch a typo. A refusal can be passing (a port in use), and the admin's input shouldn't vanish. `status` is the plugin's own report, so WP5 and WP8 define its shape | 2026-12-02 |
| D-35 | **Choices made while building bus numbers and the live send route (WP4b), for review:** a bus keeps its number when it takes a role, so a holder may have one, and the stock Master and Preview have none (`null` in the API, no key in the file); a holder that hands its role on with no number gets the lowest free one; numbers run 1..999; renumbering to a number another bus has is refused (409, naming that bus), never swapped, and anything but a whole number 1..999 is 400; numbering a show on load is not reported as a migration, and in a hand-edited file the first bus in mixer order keeps a duplicated number while the others, and any bad number, get the lowest free one; `number` is written only when set, with no `busSchema` bump; `POST …/send` requires `levelDb`, unlike `/pan`; the number sits at the left of the strip header and is renumbered by double-clicking it or by Renumber in the strip menu, not in the channel view | as listed; strip the number when a bus takes a role; swap on a clash; no upper bound; report numbering as a migration; a missing level read as unity, as `/pan` reads a missing pan as centre; renumber in the channel view | A number that changes when a role moves breaks the layouts D-26 exists to keep, while `master`/`preview` already name the holder. A swap would move a bus some surface is pointed at without anyone asking. 999 fits on the strip and in any surface's number entry. Every show from before 2.7 would otherwise open with a migration banner about something nobody can hear. LivePlay 2.6 ignores an additive key (checked against the 2.6.0 server), though a show saved by 2.6 loses the operator's numbers and is numbered again in mixer order. A send jumping to 0 dB mid-show is worse than a refused call. The number is part of what identifies a strip, and the channel view edits one strip at a time | 2026-12-05 |
| D-36 | **Choices made while building the network layer (WP5), for review:** every build has the OSC plugin, off (the test build's stand-in, as `osc`, leaves it out); an empty allow-list admits this computer (127.0.0.0/8, `::1`) with control, and with entries the most specific one holding the address decides, this computer included; a UDP source becomes a client with its first valid OSC packet, and any packet from it renews its lease, even one that isn't OSC; a lease or allow-list change applies at once to the clients already here, and a client the list no longer admits is forgotten (its TCP connection closed); a TCP connection is a client while it is open, with no lease; its framing is read from its first byte (`0x00` a length prefix; END, `/` or `#` SLIP, so SLIP without the leading END works), anything else closes it, and replies use its framing; over 1 MiB waiting to be sent closes it, until WP8's budgets; past `maxClients` a new UDP source is told so (at most once a second) and a new TCP connection is closed unanswered; errors: 20 at once, refilled at 20 a second per client, the rest counted and logged once a minute; a UDP answer over 8192 bytes is refused, saying to ask over TCP; `/liveplay/replyPort` is UDP only, same host, 0 resets it, and `/liveplay/disconnect` forgets it with the token; `/liveplay/connect` answers `{"login": bool}`, a refused connect forgets any earlier token, and a token revoked later is noticed at its next use ("connect again"); `/liveplay/disconnect` has no reply; moving the UDP socket keeps its clients (they lapse unless they follow), turning UDP off forgets them, and moving the TCP listener closes its connections; a port that can't be bound is reported in the status and tried again every 5 s, and any save, changed or not, tries at once; the port is not refused when saved, so `osc.port` equal to LivePlay's own HTTP port fails for TCP and works for UDP; TCP sets `SO_REUSEADDR` except on Windows; each client's messages run in order, four clients at a time, at most 1024 waiting per client (the rest dropped and counted); `status` is `{udp, tcp, clients, counters}` (`OscPluginStatus` in `reference.json`), and the counters survive turning OSC off and on; an address WP5 doesn't know is an error ("LivePlay has no OSC address …") until WP6 | as listed; ship the plugin only when turned on; this computer as `read`; the first matching entry; admit on any packet; leases only from the next packet; a lease for TCP too; always SLIP; refuse the port on save; `SO_REUSEADDR` everywhere or nowhere; one thread for every client | Off, the plugin holds no thread and no socket, and every build runs the same code. An empty list is the out-of-the-box state, and the operator at the computer already controls it. Most specific wins is how routing reads a list, so a desk's /32 inside a read-only subnet controls whatever the order. Garbage making clients would let a port scan fill the table. A shortened lease or a removed entry must take effect for whoever is already here, or it is no setting. A device that has spoken one framing answers in it, and a stream that is neither can't be resynchronised. A client told why it was turned away can tell its operator; TCP has nowhere to say it before the connection exists. 20 a second is plenty for a typo and nothing for a flood. A rebind is often a retry on the same address, and clients that follow lose nothing. Refusing a port on save would need the server's own port inside the setting's validation, while a failed bind already says why. On Windows `SO_REUSEADDR` lets a socket share a port another one is listening on (LivePlay's own HTTP port included: checked), while elsewhere it only skips `TIME_WAIT` (Linux: checked). Four lanes keep a slow client from holding up the others without a thread each | 2026-12-05 |
| D-37 | **Decided with the user while building the commands (WP6):** WP7 takes every leaf, read or written, and all eight queries (`/liveplay/state`, `/cuelist`, `/buses`, `/cart/pages`, `/tabs`, `/engine/stats`, `/health`, `/whoami`); until then each answers an error naming WP7 (meters WP10, subscriptions WP8). `ApiClient::request` takes an optional time limit for one call; the default stays 2 s, and the calls that may wait on a cue still decoding (GO, a cue's play, a cart's play, preview, project load) and the tunnel get 25 s. **Choices made while building it, for review:** `osc.json` is compiled into the server, and the plugin refuses to start if it and the build's handlers disagree; a cue number plays through `play_index`, counted from the show's `indexDisplayStart`; `arm`, `select` and `bind` refuse a uuid the show hasn't; a pattern never reaches the session, the tunnel or what LivePlay sends, and one reaching commands and values, or two commands, is refused; a pattern's targets are the show's own addresses (cue numbers, then `selected`, `next`, `current`; carts; buses in mixer order), one target per cue, cart or bus however many spellings matched; a release (0, `F`, `N`, an empty string) is ignored, unanswered; `ok` carries the API's answer for one target and `{targets}` for several; turning `alwaysReply` on answers `ok`, and `/liveplay/disconnect` turns it off; several targets failing are one error naming the first five, `denied` if all were; the API's 401 and 403 are `denied`, and no answer is "may or may not have happened", never retried; the read role is refused a write (a command, or a leaf given a value) before the login is checked; the tunnel takes GET, POST, PUT, PATCH and DELETE, on a path under `/api/` with no `%` or `\` before the query, nothing outside printable ASCII, no `#` and no empty, `.` or `..` part, that is a route of that method in the catalog, not excluded or deferred; the read role may only GET a route that doesn't act; its answer is sent whatever `alwaysReply` says, outside the error budget; a `/liveplay/reply/…` sent to LivePlay is dropped, unanswered; a cart stop without a fade is the cart's stop (the cue's own fade), and with a fade or a cut the cue's stop (`osc.json`'s covers say so); a uuid goes into a request path as it is, and one with a character outside RFC 3986's `pchar` (or `%`) is refused; Preview's mono toggle reads the summary and sets the opposite; a handler that throws is an error reply and a log line | as listed; the leaves in WP6 with the commands; one longer limit for every call; read `osc.json` from disk; play a number by its uuid after reading the playlist; trust the routes with any uuid; let a pattern reach several commands; one target per address matched; answer a release; retry a call that got no answer; answer a reply with an error; percent-encode uuids | A leaf written without the reads beside it couldn't be checked by parity, and the state model is what WP7 builds. Most calls should fail fast, while a play may wait up to 20 s for a cue still decoding. A map the binary carries can't go missing or drift from its handlers, and a mismatch is a build mistake that should stop OSC at start, not at the first message. `play_index` is what the desktop's number entry sends, with no playlist read. The selection and Up Next routes take any uuid and would set state from it. One command per pattern keeps a typo from stopping every cue and playing every cart, and a cue reached as `3` and as `next` must not toggle twice. A button sends 0 when let go, and answering it would double the traffic. A call that got no answer may have run, and a second GO plays the next cue. The deny-list is the server's own limits on API tokens and non-admins plus what this log excludes. Two servers answering each other's replies would never stop. Crow matches path parts without decoding them, so an encoded uuid would not be found | 2026-12-06 |
| D-38 | **Decided with the user while building the state model and reads (WP7):** `/liveplay/whoami` is the OSC client that asks: REST's `clientIp` and `isLocal` for it, then `transport`, `role`, `connected` (it has given an API token) and `login` (LivePlay's login is on); a cue's `duration` is its trimmed length, in point to out point. **Choices made while building it, for review:** every leaf reads REST at that moment, each route once per message however many leaves a pattern reads; the show's document (the playlist, the header with its settings, the cart-only items) is the one thing kept between messages, read again after a `doc_patch` that changes it, the session's `playback_snapshot`, more than 4096 frames waiting at once, or once it is 5 s old; leaves read with the plugin's own credential (any API token reads the same), writes and queries go as the client; a bus is read from `GET /api/buses`; the sequencer's wait (`/liveplay/advance/…`) comes only from `advance_pending` frames, so it is not pending until the first one after OSC starts, and a show loading ends it; `/liveplay/notify/<op>` is made for every `doc_patch` op except a connection's own (`meter_hz_changed`, `prefs_changed`, `client_views`, `client_view_id`), the frame less its `type` as JSON text, with `/liveplay/cuelist/changed` (an item added, removed or moved, a show loaded) and `/liveplay/tabs/changed`, all held for WP8 to deliver; a boolean is `,i` 0 or 1, null is `N`, an integer `,i` (`,h` past 32 bits), an object JSON text; `current` is the cue fired last that is playing or fading in, else the one fired last that is paused (Stop Current's order), never one fading out; a cue on air reads the summary's elapsed, remaining and length, and a stopped one has played none of its trimmed length, taken from the item's `duration` as `GET /api/cues` reads it (an item without one reads 0 until it plays); time text is `MM:SS.t` floored, `h:mm:ss` from an hour, remaining with a minus sign; an empty cart reads `""` and stopped and has no volume, length or time (an error naming the cart; a pattern passes over it), and a cart that plays a playlist tab reads the tab's name and colour, type `tab`, playing while any of its cues does; a cue's volume is in dB and is written to the item's linear 0 to 2 (+6.02 dB at most); a setting is written as its type and checked against what the route stored (a number it clamped answers what it kept, an object it tidied is taken, anything else it didn't store is an error), `N` clears a nullable one, and the computed `outputTargetLevels` is read-only; an EQ band is written as a list reaching it, so the bands a bus has and the next one (up to 32) can be written; a bus's output half, a send's tap and an EQ band are read, then written whole, so another operator's change between the two is lost, as from the desktop; a new output type routes the bus to that type's own target (`bus` the master bus, `output` the output the master bus plays to), the type a bus has keeps its target, and a bus going to no output takes a type before a target; a write answers what it wrote, read again, on the address it was sent, a bus renumbered by it included; a pattern read answers every concrete address it matched (cue 3 and cue `selected` both), a pattern write needs one writable kind of leaf and reaches each thing once; a pattern reads at most 256 values over UDP and 4096 over TCP; a target with nothing to read is passed over when a pattern found several; queries are never matched; meters only by a pattern that starts `/liveplay/meter/` (WP10's error until then), `/liveplay/version` like any leaf; a read-only leaf given a value says so before the role check; the master's outputs are 1 to `masterChannels` (the API's channel 0 is output 1); continuous leaves (gains, faders, pan, send levels, DSP values) are read now, and a write to one is an error naming WP9 | as listed; a model of every leaf kept from frames (WP8 diffs what subscribers see); keep the document until a frame says otherwise; the summary's bus list (it has no DSP or sends); `whoami` as the plugin's own connection; the file's whole length; answer a renumber with an error; keep the old target with a new type, or refuse a type without a target; a pattern write naming each address it matched | Most of what a leaf reports has no frame that carries it whole, so a value kept from frames would drift from what REST says, and the accept test is that they agree at that moment. The document is the expensive read (every item, paged) and the one most leaves need; its frames name every change to it except a save carrying the desktop's document, which the 5 s age covers. A client asking who it is wants itself, and the server's own connection is always the loopback. The trimmed length is what plays and what the desktop shows. REST drops a target sent with `none` and refuses `bus` or `output` without one, so with the type and target as two leaves a bus sent to no output could never be routed again over OSC. A renumber that answered an error after it succeeded would be retried | 2026-12-06 |
| D-39 | **Decided with the user while building subscriptions and broadcast-all (WP8):** a client chooses how on and off are sent to it with `/liveplay/booleans ,s tf` or `int` (the default), for its pushes and its read answers alike, and `/liveplay/disconnect` resets it; a notification (`/liveplay/notify/<op>`) reaches only a subscription whose pattern starts `/liveplay/notify/`, as meters need theirs named, while `//` still reaches `/liveplay/cuelist/changed` and `/liveplay/tabs/changed`; time values come from reading `GET /api/state/summary` again at the fastest rate a subscription or destination asks for (never above the server's meterHz) while a cue is on air or the sequencer waits, not from the meters frame. **Choices made while building it, for review:** what is pushed is found by reading again and comparing with the last value read (D-38's model): a watcher thread reads every value a pattern reaches 5 ms after a frame that may have changed it or a kick (a new subscription or destination, a client's write), and once a second whatever happens; between passes it keeps each route it read until a frame names it (each `doc_patch` op mapped to the routes it can change; `event_fired` to none; an op it doesn't know, a show loaded or frames lost to all) or it is too old (the summary and a load's progress 1 s, the rest 5 s), so a change no frame announces is at most that late; a value is sent when it differs from the last read, once, as it is when the flush takes it; a flush every 20 ms sends each sink, in order, its notifications (at most 256 waiting, the oldest dropped and counted; a changed message without arguments waits once), its state values, then the time values whose rate is due, each rate on its own beat, within its byte budget (`osc.clientBytesPerSecond`, banking a quarter second's bytes so a snapshot starts at once; the message that crosses it goes and is repaid); a bundle is kept to 1400 bytes (an Ethernet MTU less the IP, UDP and a tunnel's headers), timetag 1 (now); a push over 8 KiB is never sent over UDP (counted as `pushDropped`); a TCP client with 64 KiB its socket hasn't taken is skipped until it catches up, and closed once its socket has taken nothing for 2 s while something waits (WP5's 1 MiB cap stands); a new subscription or destination is sent every known value it reaches (its snapshot), and subscribing again to a pattern it holds sets the rate and sends that snapshot again; a rate is rounded to whole times a second, 1 to the server's meterHz, 10 by default for a client and the destination's `timeHz`; subscribing needs the read role (with the login on, after `/liveplay/connect`), and with the login on a client whose token is no longer valid loses its subscriptions within a second; a destination at the address and port a UDP client's replies go to is sent through that client (both sinks' patterns, each value once, the client's `bundles` and `booleans` where it chose them, else the destination's), and sends for itself again when the client goes; a destination is sent from OSC's own UDP socket where that can reach it (a device sees LivePlay's port), else from a socket of its own, so UDP off still broadcasts; a host name is looked up off the I/O thread, IPv4 first, again every 60 s, and every 5 s while it can't be found (keeping its last address); a save that leaves a destination as it was keeps its sink and doesn't send its snapshot again; OSC's UDP socket asks for 1 MiB receive and send buffers and allows broadcast addresses, and the status reports the receive buffer the system gave; `cue_state` isn't sent as `/liveplay/notify/cue_state` (it isn't a `doc_patch` op, and osc.json's notify covers don't list it) | as listed; values kept from frames (D-38 chose REST); notifications to `//`; time from the meters frame or a clock of the plugin's own; a time value at every change; a TCP queue without bound; values pushed from the OSC socket only; one sink per device whatever its role | Reading again is what makes a pushed value agree with REST at that moment, as a read does; mapping each frame to the routes it can change keeps a pass to a few milliseconds (2.3 ms for a three-cue show's 1110 values, measured). A device that wants T and F, or 1 and 0, wants it for reads too, or the same leaf would arrive two ways. `//` sending every notification would double each change for a client that wanted values, and a notification is JSON, not a value. The summary is what REST says the time is, so a pushed time agrees with a read of it; the meters frame carries no cue times. Banking a quarter second starts a snapshot at once without letting a client burst without bound. A TCP reader that stops must not hold the plugin's memory. D-11 asks that a device both subscribing and a destination get each change once. Sending from LivePlay's port lets a device that answers to its sender reach it | 2026-12-13 |

## Open questions and deferred work

All design questions raised during planning (Q-1 to Q-8) are decided: D-23 to D-30. Where the bus number sits in the
desktop UI was decided in WP4b (D-35). Remaining:

| Item | Status |
|---|---|
| Analyser spectrum over OSC (`/liveplay/meter/bus/<bus>/spectrum`) | Deferred (D-14) |
| DNS-SD advertising (`_osc._udp`, `_osc._tcp` with OSC 1.1 TXT keys) | Deferred (D-14) |
| Timetag scheduling of bundles | Deferred; v1 runs bundles immediately, in order |
| OSC clients listed in `GET /api/clients` | Deferred; `GET /api/osc/status` (admin) covers it for v1 |
| macOS: `SO_REUSEADDR` follows BSD rules there, which may let OSC bind one address on a port the HTTP server holds on every address (`osc.bind` set, the server bound to `0.0.0.0`, the same port) | Untested (no Mac); checked when macOS first builds (WP12, D-32). Refusing `osc.port` equal to the server's port on save would close it |
| Windows: another program run by the same account can bind OSC's port with `SO_REUSEADDR` and receive its packets (`SO_EXCLUSIVEADDRUSE` prevents it) | For review (WP5); not guarded |
| UDP receive buffer: the socket kept the OS default, so a burst could be dropped by the kernel before OSC read it (seen on Linux in WP6, under a sanitizer: every datagram read was answered) | Done in WP8 (D-39): it asks for 1 MiB, and `udp.receiveBuffer` in `GET /api/osc/status` says what the system gave: 1 MiB on Windows and in WSL (whose `net.core.rmem_max` is 4 MiB). Linux gives at most `net.core.rmem_max`; asio halves the kernel's figure there, which counts the kernel's bookkeeping, so the status shows the part left for data. Not tried: a Linux whose `rmem_max` is below 1 MiB, or macOS |
| Out-of-process (sidecar) build behind the same `ApiClient` | Possible later; not planned |
| OSCQuery | Not planned |

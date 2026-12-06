#pragma once
// =============================================================================
// liveplay/plugins/service.hpp — the service plugin API
// -----------------------------------------------------------------------------
// A service plugin is a long-running part of the server that is not part of
// the show engine: the OSC control interface is the first. It starts after
// the control server is listening and stops before it does
// (plugins/registry.hpp runs that).
//
// Its only window onto LivePlay is an ApiClient: the REST API and the
// WebSocket stream, through the same front door as any client, so it is held
// to the API's rules (authentication, masking, validation) and needs no core
// header. Plugin code must not include liveplay/core, liveplay/audio,
// liveplay/net or Crow; docs-site/scripts/check-osc-map.mjs checks the OSC
// plugin's directory for it.
//
// The design is in docs/osc/OSC_OVERVIEW.md (D-01) and the contract in
// docs/osc/OSC_DEV_GUIDE.md §4.
// =============================================================================
#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace liveplay::plugins {

// One answer from the API. `status` is the HTTP status (0 when no answer came
// back: the server was unreachable or the call timed out, and `error` says
// which); `body` is the parsed JSON body, or null.
struct ApiResponse {
    int            status = 0;
    nlohmann::json body;
    std::string    error;
};

// A live frame subscription: destroy it to stop the callbacks.
using FrameSubscription = std::unique_ptr<void, void (*)(void*)>;

class ApiClient {
public:
    virtual ~ApiClient() = default;

    // A REST call through the front door, e.g. ("POST", "/api/transport/go").
    // `bearer` sends that API token instead of the plugin's own credential, so
    // a command acts as the client that sent it. Blocks until the answer (or
    // its timeout); never call it from a thread that must not block.
    //
    // `timeout` is how long to wait for the answer; without one, the client's
    // own (2 s for the server's). Some routes are slow by design: a play waits
    // up to 20 s for a cue that is still decoding, so a caller that fires cues
    // asks for longer rather than reporting "no answer" for a cue that starts.
    virtual ApiResponse request(std::string_view method, std::string_view path,
                                const nlohmann::json* body = nullptr,
                                std::string_view bearer = {},
                                std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;

    // A WebSocket command as the API defines it, e.g.
    // {"type": "set_next_item", "item_uuid": "..."}, checked against the same
    // credential rules as a socket. `status` is 200 when it ran (`body` is the
    // reply a socket would get, such as a pong, or null), 400 when it was
    // refused (`body` is the {"type": "error", "message": ...} a socket would
    // get), and 401 without a valid credential. The commands that set
    // something about one connection (set_locale, set_meter_hz, set_view,
    // set_analyser) are refused: there is no connection here. It runs in this
    // thread, in the server, so it has no timeout: it returns when the command
    // has run, as a socket's command would.
    virtual ApiResponse command(const nlohmann::json& ws_message,
                                std::string_view bearer = {}) = 0;

    // Every frame a WebSocket session receives, in the order it receives
    // them: a playback_snapshot within one broadcast tick of subscribing,
    // then meters, cue_state and doc_patch frames. Secrets are masked as they
    // are for an API token's socket.
    //
    // The callback runs under the control server's WebSocket lock, so it must
    // only enqueue: it may take its queue's own lock and nothing else, and
    // may not call the API. Destroying the handle stops the callbacks; once
    // the destructor returns, none is running or will run. So never destroy
    // it from inside the callback, or while holding the lock the callback
    // takes.
    virtual FrameSubscription on_frame(std::function<void(std::string frame)> cb) = 0;

    // Whether the server requires a login.
    virtual bool auth_required() = 0;

    // What a bearer token is: true for an API token, false for a user's
    // session token, nullopt when it is not valid at all.
    virtual std::optional<bool> token_is_api(std::string_view bearer) = 0;
};

// The registry calls one plugin's methods one at a time, never two at once,
// from the server's main thread (start, stop) or an HTTP handler thread
// (apply_config, status). Each call should return promptly: a plugin's own
// work belongs on its own threads. None of them may make an API call that
// reaches this plugin's registry entry (its own status or settings routes),
// since the registry holds the plugin's lock while it waits.
class ServicePlugin {
public:
    virtual ~ServicePlugin() = default;

    // A short lowercase name, unique among service plugins: "osc". It names
    // the plugin in the log, its settings and its status route.
    virtual std::string id() const = 0;

    // Start working. `api` outlives the plugin. Throwing means "cannot start":
    // the error is logged, stop() is called once so the plugin can release
    // whatever it had already started, the plugin is destroyed, and the server
    // carries on without it.
    virtual void start(ApiClient& api, const nlohmann::json& config) = 0;

    // A changed configuration, applied live (D-20). Throwing reports the
    // change as refused; the plugin keeps running.
    virtual void apply_config(const nlohmann::json& config) = 0;

    // A snapshot for the plugin's status route: clients, counters.
    virtual nlohmann::json status() const = 0;

    // Stop working and join every thread the plugin started. Called once
    // after a successful start, or after a failed one. The plugin is destroyed
    // right after.
    virtual void stop() = 0;
};

} // namespace liveplay::plugins

#pragma once
// =============================================================================
// plugins/osc/handlers.hpp — what each address of the map does
// -----------------------------------------------------------------------------
// Every handler osc.json names ("cue.play", "transport.go") is a function in
// this table, so the map decides what exists and this decides what it does.
// The plugin refuses to start when the two disagree in either direction
// (docs/osc/OSC_DEV_GUIDE.md §5.2): a handler the map names that this build
// lacks would leave addresses that answer nothing, and one it has that the map
// doesn't name is a command nobody can send.
//
// A handler runs once per target, on its client's lane (dispatch.hpp), after
// the dispatcher has checked the client's role and login, parsed the
// arguments by the address's kind, and refused a pattern a single-target verb
// can't take. It reaches LivePlay only through the API, as the client: with
// the client's own API token when it connected with one (§3.9).
//
// The files:
//   handlers.cpp            what they share, and the table
//   handlers_transport.cpp  GO, stops, panic, pause, selection, Up Next, show mode
//   handlers_cue.cpp        /liveplay/cue/<cue>/… (and the cue verbs of carts)
//   handlers_cart.cpp       the cart wall: play, stop, bind, clear
//   handlers_master.cpp     master and Preview
//   handlers_bus.cpp        the bus toggles
//   handlers_project.cpp    load, close, save
//   tunnel.cpp              /liveplay/api
//   handlers_later.cpp      what later work builds (reads, subscriptions,
//                           meters), and what only LivePlay sends
// The session's addresses (ping, connect…) are the dispatcher's own.
// =============================================================================
#include "address_map.hpp"
#include "args.hpp"
#include "clients.hpp"
#include "space.hpp"

#include "liveplay/osc/codec.hpp"
#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liveplay::plugins::osc {

// A play waits up to 20 s for a cue that is still decoding
// (ProjectState::play_item), and a show takes a moment to load: what can
// start a cue, load a show, or go through the tunnel waits this long for its
// answer. Everything else keeps the ApiClient's own 2 s.
inline constexpr std::chrono::milliseconds kSlowCall{25'000};

// A client as one message sees it, copied under the lock.
struct Who {
    ClientId    id = 0;
    Transport   transport = Transport::udp;
    Role        role = Role::control;
    std::string token;          // never logged
    std::string label;
    bool        always_reply = false;
};

// How one call of a handler ended.
struct Outcome {
    enum class Status { ok, error, denied };
    Status         status = Status::ok;
    std::string    message;   // error, denied: why, in words an operator can act on
    int            http = 0;  // the API's status, when it answered
    nlohmann::json data;      // ok: the data of an "ok" reply (only sent after /liveplay/alwaysReply 1)
    // Sent as it is, whatever alwaysReply says: a pong, the tunnel's answer.
    std::optional<liveplay::osc::Message> answer;
    // Nothing to send even after alwaysReply (/liveplay/disconnect).
    bool           quiet = false;

    static Outcome ok(nlohmann::json data = nullptr);
    static Outcome error(std::string message, int http = 0);
    static Outcome denied(std::string message);
    bool good() const { return status == Status::ok; }
};

// The API as one client reaches it: with its own API token when it connected
// with one, else as the plugin (§3.9).
class ClientApi {
public:
    ClientApi(ApiClient& api, std::string token) : api_(api), token_(std::move(token)) {}
    ApiResponse request(std::string_view method, std::string_view path, const nlohmann::json* body = nullptr,
                        std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
        return api_.request(method, path, body, token_, timeout);
    }
    ApiResponse command(const nlohmann::json& message) { return api_.command(message, token_); }

private:
    ApiClient&  api_;
    std::string token_;
};

// Everything one call of a handler may use.
struct Call {
    const AddressMap&             map;
    const Who&                    who;
    const Address&                address;   // the map's entry
    const liveplay::osc::Message& message;   // as sent
    const Parsed&                 args;      // triggers and value addresses
    const Target&                 target;
    ClientApi&                    api;
    Show&                         show;      // reads, once per message
};

using Handler      = std::function<Outcome(const Call&)>;
using HandlerTable = std::map<std::string, Handler, std::less<>>;

// What an API answer means for OSC: 2xx is ok (its body the data), 401 and
// 403 are denied, no answer at all says it may still have happened, and
// anything else is an error in the API's own words.
Outcome from_api(const ApiResponse& r);

// `label: message`, unless the message already starts with the label (or
// there is none). How a pattern's failures are listed.
std::string labelled(std::string_view label, std::string_view message);

// A stop's body: {} when the message named no fade, {"fade_ms": n} for
// `fade <seconds>`, {"fade_ms": 0} when `cut`. nullopt, with `why`, for a
// negative fade.
std::optional<nlohmann::json> fade_body(const Parsed& args, bool cut, std::string& why);

// Whether a uuid can go into a request path as it is. The control server
// matches path parts as sent, without decoding them, so a uuid is never
// percent-encoded: one with a character a path can't carry is refused.
bool path_safe(std::string_view uuid);

// The cue a target names: the one a pattern found, the uuid the address
// spelled, a cue number or shortcut word resolved, or the cue a cart plays.
// nullopt, with `why`, when there is none.
std::optional<std::string> cue_of(const Call& c, std::string& why);

// The tunnel's rules (§3.5): "" when `method path` may go through for a client
// with `role`; otherwise why not, and no request is made. The path must name
// a route of the API catalog that osc.json doesn't exclude (its excluded HTTP
// keys are the deny-list, which check-osc-map.mjs holds to the server's own
// api_token_forbidden() and Admin routes), never /api/osc, and only a GET of
// a route that changes nothing for a client with the read role. `denied` is
// set when it is the role that refuses it.
std::string tunnel_refusal(const AddressMap& map, std::string_view method, std::string_view path, Role role,
                           bool* denied = nullptr);

void add_transport_handlers(HandlerTable& t);
void add_cue_handlers(HandlerTable& t);
void add_cart_handlers(HandlerTable& t);
void add_master_handlers(HandlerTable& t);   // master and Preview
void add_bus_handlers(HandlerTable& t);
void add_project_handlers(HandlerTable& t);
void add_tunnel_handler(HandlerTable& t);
void add_later_handlers(HandlerTable& t);    // reads, subscriptions, meters; LivePlay's own messages

// Every handler but the ones the dispatcher answers itself
// (Dispatcher::own_handlers(): the session's, and /liveplay/version).
HandlerTable handler_table();

// "" when the map and this build agree: every handler the map names is in
// `table` or `own`, and every one of those is named. Otherwise what differs.
std::string handler_disagreement(const AddressMap& map, const HandlerTable& table,
                                 const std::vector<std::string_view>& own);

} // namespace liveplay::plugins::osc

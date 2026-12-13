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
//   handlers_bus.cpp        the bus toggles, and every bus leaf
//   handlers_project.cpp    load, close, save; the project's leaves
//   handlers_query.cpp      the structured reads (/liveplay/state, /cuelist…)
//   tunnel.cpp              /liveplay/api
//   handlers_later.cpp      what later work builds (meters), and what only
//                           LivePlay sends
// The session's addresses (ping, connect, subscribe…) are the dispatcher's own.
//
// A leaf (§3.2) is a Reader and, when it is writable, a Writer, joined by
// leaf(): no argument reads it, one writes it (coerced to the leaf's type)
// and reads it again, and either way the value goes back on the leaf's own
// address (§3.4), whatever alwaysReply says. A continuous leaf (gains,
// faders, pan, sends, DSP values: §3.8) is read here and written by WP9.
// =============================================================================
#include "address_map.hpp"
#include "args.hpp"
#include "clients.hpp"
#include "space.hpp"

#include "liveplay/osc/codec.hpp"
#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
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
    std::string ip;             // as GET /api/whoami would show it: "127.0.0.1", "::1"
    bool        local = false;  // a loopback address: this computer
    bool        tf = false;     // /liveplay/booleans tf: a boolean answers T/F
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
    // An error that only says there is nothing here to read (an empty cart's
    // volume): a pattern passes over it; a named address answers it.
    bool           absent = false;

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
    // Whether LivePlay's login is on.
    bool login() { return api_.auth_required(); }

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

// ---- Leaves -----------------------------------------------------------------

// What a leaf holds right now: a value; or nothing to read here (`absent`,
// with why); or why it couldn't be read.
struct Value {
    std::optional<liveplay::osc::Arg> arg;
    std::string why;
    bool        absent = false;

    static Value of(liveplay::osc::Arg a);
    static Value none(std::string why);   // absent
    static Value fail(std::string why);
};

// What a leaf's type sends (D-08): a float, an int, a bool as an int 0/1,
// text. nil (N) where the API has null.
Value real_value(double v);
Value int_value(long long v);
Value bool_value(bool v);
Value text_value(std::string v);
// A JSON value as `type` ("float", "int", "bool", "string", "enum",
// "object", "any") sends it: null is N, an object or array its JSON text.
Value json_value(const nlohmann::json& v, std::string_view type);

using Reader = std::function<Value(const Call&)>;
// Writes the value, already coerced to the leaf's type: a number, a bool,
// text, null or (type "object") an object. A Writer for type "any" coerces
// c.message.args[0] itself.
using Writer = std::function<Outcome(const Call&, const nlohmann::json& value)>;

// A leaf's handler: no argument reads, one writes (and reads again), more is
// an error; a read-only leaf refuses a value, and a continuous one says WP9
// writes it.
Handler leaf(Reader read, Writer write = nullptr);

// One argument as `type` takes it (§3.2): f, d, i and h for a number (a
// whole one for "int"); a bool as args.hpp reads one; text for "string" and
// "enum" (one of `values`); JSON text of an object for "object"; N for null
// when `nullable`. nullopt, with why.
std::optional<nlohmann::json> coerce(std::string_view type, const std::vector<std::string>& values, bool nullable,
                                     const liveplay::osc::Arg& v, std::string& why);
// As the address's entry in osc.json says.
std::optional<nlohmann::json> coerce(const Address& a, const liveplay::osc::Arg& v, std::string& why);

// Where a leaf's value goes: the concrete address the target came from, or
// the address as sent.
const std::string& answer_address(const Call& c);

// Whether a leaf's value is a boolean (1/0, or T/F to a client or destination
// that asked for them): the map's type, or a show setting's own.
bool boolean_leaf(const AddressMap& map, const Address& a, const Target& t);

// A leaf's answer as one client takes it: a boolean as T/F when it asked.
liveplay::osc::Message as_booleans(liveplay::osc::Message m, bool tf);

// A string field of an object; "" when it isn't one.
std::string text_of(const nlohmann::json& j, const char* key);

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
void add_query_handlers(HandlerTable& t);
void add_later_handlers(HandlerTable& t);    // meters; LivePlay's own messages

// Every handler but the ones the dispatcher answers itself
// (Dispatcher::own_handlers(): the session's, and /liveplay/version).
HandlerTable handler_table();

// "" when the map and this build agree: every handler the map names is in
// `table` or `own`, and every one of those is named. Otherwise what differs.
std::string handler_disagreement(const AddressMap& map, const HandlerTable& table,
                                 const std::vector<std::string_view>& own);

} // namespace liveplay::plugins::osc

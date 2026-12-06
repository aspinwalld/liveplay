// =============================================================================
// plugins/osc/dispatch.cpp — see dispatch.hpp
// =============================================================================
#include "dispatch.hpp"

#include "replies.hpp"

#include "liveplay/logger.hpp"
#include "liveplay/osc/pattern.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <set>
#include <utility>

namespace liveplay::plugins::osc {

namespace {

using liveplay::osc::Arg;
using liveplay::osc::Message;

constexpr auto        kLogRefusalsEvery = std::chrono::minutes{1};
constexpr std::size_t kListedFailures   = 5;   // a pattern's error names this many

constexpr std::string_view kCartForms =
    "a cart is /liveplay/cart/<page>.<cart>/…, /liveplay/cart/page/<page>/<cart>/… or "
    "/liveplay/cart/slot/<slot>/… (pages and carts count from 1, slots from 0)";

bool digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// /liveplay/cart/<n>/…: a cart named without its page (§3.1).
std::optional<std::string> bare_cart(std::string_view a) {
    constexpr std::string_view root = "/liveplay/cart/";
    if (!a.starts_with(root)) return std::nullopt;
    const auto rest = a.substr(root.size());
    const auto part = rest.substr(0, rest.find('/'));
    if (!digits(part)) return std::nullopt;
    return std::string{part};
}

// What makes two of a pattern's targets one: the same cart, cue or bus,
// reached by two spellings (cue 3 and cue selected).
std::string identity(const std::string& address, const Target& t) {
    if (t.slot) return "slot " + std::to_string(*t.slot);
    if (!t.item_uuid.empty()) return "cue " + t.item_uuid;
    if (!t.bus_id.empty()) return "bus " + t.bus_id;
    return "address " + address;
}

std::string some_addresses(const std::vector<const Address*>& list) {
    std::string out;
    for (std::size_t k = 0; k < list.size() && k < 4; ++k) out += (k ? ", " : "") + list[k]->address;
    if (list.size() > 4) out += std::format(" and {} more", list.size() - 4);
    return out;
}

} // namespace

const std::vector<std::string_view>& Dispatcher::own_handlers() {
    static const std::vector<std::string_view> names{"session.ping",       "session.connect",     "session.disconnect",
                                                     "session.reply_port", "session.always_reply", "system.version"};
    return names;
}

std::string Dispatcher::check_handlers() {
    return handler_disagreement(AddressMap::embedded(), handler_table(), own_handlers());
}

Dispatcher::Dispatcher(ApiClient& api, Shared& shared, Send send)
    : api_(api), shared_(shared), send_(std::move(send)), map_(AddressMap::embedded()), handlers_(handler_table()),
      lanes_(4, 1024) {}

Dispatcher::~Dispatcher() { stop(); }

void Dispatcher::stop() { lanes_.stop(); }

void Dispatcher::post(ClientId id, Message m) {
    if (!lanes_.post(id, [this, id, m = std::move(m)] { handle(id, m); })) ++shared_.counters.lane_drops;
}

std::optional<Who> Dispatcher::who(ClientId id) const {
    std::lock_guard lk{shared_.mutex};
    const Client* c = shared_.clients.find(id);
    if (!c) return std::nullopt;
    return Who{c->id, c->transport, c->role, c->token, c->label(), c->always_reply};
}

void Dispatcher::handle(ClientId id, const Message& m) {
    const auto w = who(id);
    if (!w) return;   // expired or closed while it waited
    const std::string outcome = liveplay::osc::is_pattern(m.address) ? pattern(*w, m) : literal(*w, m);
    // The connect's argument is a token: it is never logged, and no other
    // argument is either.
    Logger::debug("OSC: {} {}{} -> {}", w->label, m.address,
                  m.address == "/liveplay/connect" ? " (token not logged)" : "", outcome);
}

std::string Dispatcher::literal(const Who& w, const Message& m) {
    const auto match = map_.find(m.address);
    if (!match) {
        if (const auto n = bare_cart(m.address))
            return refuse(w, m.address, "error", std::format("there is no cart {}: {}", *n, kCartForms));
        return refuse(w, m.address, "error", "LivePlay has no OSC address " + m.address);
    }
    const Address& a = *match->address;
    if (a.kind == Kind::session) return session(w, m, a);
    if (a.handler == "system.version") return version(w, m);
    Show show{api_};
    // What only LivePlay sends: no session needed to be told so.
    if (a.kind == Kind::out) return run(w, m, a, Parsed{}, {literal_target(*match)}, show);
    Parsed args;
    if (is_command(a.kind)) {
        std::string outcome;
        auto parsed = arguments(w, m, a, outcome);
        if (!parsed) return outcome;
        if (!parsed->fire) return "a release: ignored";
        args = std::move(*parsed);
    }
    // The tunnel holds the read role to GETs itself; a leaf with a value writes.
    const bool writes = is_command(a.kind) || (a.kind == Kind::leaf && !m.args.empty());
    if (auto answered = may_not(w, m, writes)) return *answered;
    return run(w, m, a, args, {literal_target(*match)}, show);
}

std::string Dispatcher::pattern(const Who& w, const Message& m) {
    std::string why;
    const auto pat = liveplay::osc::Pattern::compile(m.address, &why);
    if (!pat) return refuse(w, m.address, "error", "that pattern can't match anything: " + why);
    // The session, the tunnel and what LivePlay sends are named, never matched.
    std::vector<const Address*> commands, reads;
    for (const auto& a : map_.addresses()) {
        if (a.kind == Kind::session || a.kind == Kind::tunnel || a.kind == Kind::out) continue;
        if (AddressMap::could_match(m.address, a)) (is_command(a.kind) ? commands : reads).push_back(&a);
    }
    if (commands.empty() && reads.empty())
        return refuse(w, m.address, "error", m.address + " matches no address a pattern can reach");
    if (!commands.empty() && !reads.empty())
        return refuse(w, m.address, "error",
                      std::format("{} matches commands and values to read ({}): a pattern may reach one command",
                                  m.address, some_addresses(commands)));
    if (commands.empty()) {
        if (auto answered = may_not(w, m, !m.args.empty())) return *answered;
        return refuse(w, m.address, "error",
                      "LivePlay's OSC interface doesn't read or write leaves yet, by pattern or by name: leaves "
                      "come with its state model (WP7)");
    }
    // One command, for however many targets: never "every cue's stop and
    // every cart's play" from a pattern that was too wide.
    if (commands.size() > 1)
        return refuse(w, m.address, "error",
                      std::format("{} matches more than one command ({}): a pattern may reach one", m.address,
                                  some_addresses(commands)));
    const Address& a = *commands.front();
    std::string outcome;
    const auto args = arguments(w, m, a, outcome);
    if (!args) return outcome;
    if (!args->fire) return "a release: ignored";
    if (auto answered = may_not(w, m, true)) return *answered;

    Show show{api_};
    const auto forms = show.concrete(a, why);
    if (!forms) return refuse(w, m.address, "error", why);
    std::vector<Target> targets;
    std::set<std::string> seen;
    for (const auto& [address, t] : *forms)
        if (pat->matches(address) && seen.insert(identity(address, t)).second) targets.push_back(t);
    if (targets.empty()) return refuse(w, m.address, "error", m.address + " matches nothing in this show");
    // D-12: a single-target verb fires nothing rather than guess which.
    if (a.single && targets.size() > 1)
        return refuse(w, m.address, "error",
                      std::format("{} matches {} targets, and {} takes one: name it", m.address, targets.size(),
                                  a.verb()));
    return run(w, m, a, *args, targets, show);
}

std::optional<Parsed> Dispatcher::arguments(const Who& w, const Message& m, const Address& a, std::string& outcome) {
    ParseResult r = a.kind == Kind::trigger ? parse_trigger(m.args, a.params) : parse_value(m.args, a.args, a.params);
    if (!r.ok()) {
        outcome = refuse(w, m.address, "error", r.error);
        return std::nullopt;
    }
    return std::move(r.parsed);
}

std::optional<std::string> Dispatcher::may_not(const Who& w, const Message& m, bool writes) {
    if (writes && w.role == Role::read)
        return refuse(w, m.address, "denied", "this client may only read: the allow-list gives it the read role");
    if (auto why = login_refuses(w)) return refuse(w, m.address, "denied", *why);
    return std::nullopt;
}

std::string Dispatcher::run(const Who& w, const Message& m, const Address& a, const Parsed& args,
                            const std::vector<Target>& targets, Show& show) {
    const auto h = handlers_.find(a.handler);
    // The plugin doesn't start without every handler (check_handlers()).
    if (h == handlers_.end()) return refuse(w, m.address, "error", "LivePlay has no handler for " + a.handler);
    // As the client: its own API token when the login is on (§3.9).
    ClientApi api{api_, api_.auth_required() ? w.token : std::string{}};
    std::vector<Outcome> outs;
    outs.reserve(targets.size());
    for (const auto& t : targets) {
        const Call call{map_, w, a, m, args, t, api, show};
        try {
            outs.push_back(h->second(call));
        } catch (const std::exception& e) {
            Logger::error("OSC: {} failed for {}: {}", a.handler, w.label, e.what());
            outs.push_back(Outcome::error(std::format("LivePlay's OSC interface failed: {}", e.what())));
        }
    }

    std::string done;
    // An answer (the tunnel's) is sent whatever alwaysReply says.
    for (const auto& o : outs)
        if (o.answer) done += (done.empty() ? "" : "; ") + reply(w, m.address, *o.answer);
    std::vector<std::size_t> failed;
    for (std::size_t k = 0; k < outs.size(); ++k)
        if (!outs[k].good()) failed.push_back(k);

    if (failed.empty()) {
        const bool quiet = std::any_of(outs.begin(), outs.end(), [](const Outcome& o) { return o.quiet || o.answer; });
        if (quiet || !w.always_reply)
            return done.empty() ? std::format("done ({} target{})", targets.size(), targets.size() == 1 ? "" : "s")
                                : done;
        const nlohmann::json data =
            targets.size() == 1 ? outs.front().data : nlohmann::json{{"targets", targets.size()}};
        return reply(w, m.address, reply_message(m.address, "ok", data));
    }
    if (targets.size() == 1) {
        const Outcome& o = outs.front();
        return refuse(w, m.address, o.status == Outcome::Status::denied ? "denied" : "error", o.message, o.http);
    }
    // Several targets: one error, naming the first few that failed.
    const bool all_denied = std::all_of(failed.begin(), failed.end(), [&](std::size_t k) {
        return outs[k].status == Outcome::Status::denied;
    });
    std::string message = std::format("{} of {} failed: ", failed.size(), targets.size());
    for (std::size_t i = 0; i < failed.size() && i < kListedFailures; ++i)
        message += (i ? "; " : "") + labelled(targets[failed[i]].label, outs[failed[i]].message);
    if (failed.size() > kListedFailures) message += std::format("; and {} more", failed.size() - kListedFailures);
    return refuse(w, m.address, all_denied ? "denied" : "error", std::move(message));
}

std::string Dispatcher::session(const Who& w, const Message& m, const Address& a) {
    if (a.handler == "session.ping") return ping(w, m);
    if (a.handler == "session.connect") return connect(w, m);
    if (a.handler == "session.disconnect") return disconnect(w);
    if (a.handler == "session.reply_port") return reply_port(w, m);
    if (a.handler == "session.always_reply") return always_reply(w, m);
    // Subscriptions (WP8): the table's.
    Show show{api_};
    return run(w, m, a, Parsed{}, {Target{}}, show);
}

std::string Dispatcher::ping(const Who& w, const Message& m) {
    return reply(w, m.address, Message{"/liveplay/pong", m.args});
}

std::string Dispatcher::version(const Who& w, const Message& m) {
    if (!m.args.empty()) return refuse(w, m.address, "error", "/liveplay/version is read-only");
    if (auto why = login_refuses(w)) return refuse(w, m.address, "denied", *why);
    std::string v;
    {
        std::lock_guard lk{version_mutex_};
        v = version_;
    }
    if (v.empty()) {
        const ApiResponse r = api_.request("GET", "/api/state/summary");
        if (r.status != 200)
            return refuse(w, m.address, "error",
                          r.status ? std::format("LivePlay answered {} when asked its version", r.status)
                                   : "LivePlay did not answer: " + r.error);
        const auto server = r.body.is_object() ? r.body.find("server") : r.body.end();
        if (server == r.body.end() || !server->is_object() || !server->contains("version") ||
            !(*server)["version"].is_string())
            return refuse(w, m.address, "error", "LivePlay's state summary has no server version");
        v = (*server)["version"].get<std::string>();
        std::lock_guard lk{version_mutex_};
        version_ = v;
    }
    return reply(w, m.address, Message{"/liveplay/version", {Arg::string(v)}});
}

std::string Dispatcher::connect(const Who& w, const Message& m) {
    if (m.args.size() != 1 || (m.args[0].type != 's' && m.args[0].type != 'S') || m.args[0].s.empty())
        return refuse(w, m.address, "error", "/liveplay/connect takes one string: an API token");
    const std::string& token = m.args[0].s;
    const std::optional<bool> api_token = api_.token_is_api(token);
    const bool login = api_.auth_required();
    std::string why;
    if (!api_token)
        why = "that is not a valid token";
    else if (!*api_token)
        why = "that is a person's sign-in, not an API token: OSC connects with an API token";
    bool log_refusal = false;
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(w.id);
        if (!c) return "the client has gone";
        // A refused connect also forgets the token it had: never a silent
        // fallback to an older identity.
        c->token = why.empty() ? token : std::string{};
        const auto now = Clock::now();
        if (!why.empty() && now - c->connect_refusal_logged >= kLogRefusalsEvery) {
            c->connect_refusal_logged = now;
            log_refusal = true;
        }
    }
    if (!why.empty()) {
        if (log_refusal)
            Logger::warn("OSC: {} was refused a connection: {}.", w.label,
                         !api_token ? "the token is not valid" : "it sent a person's sign-in token");
        return refuse(w, m.address, "denied", why);
    }
    Logger::info("OSC: {} connected with an API token.", w.label);
    return reply(w, m.address, reply_message(m.address, "ok", nlohmann::json{{"login", login}}));
}

std::string Dispatcher::disconnect(const Who& w) {
    bool had_token = false;
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(w.id);
        if (!c) return "the client has gone";
        had_token = !c->token.empty();
        c->token.clear();
        c->reply_port   = 0;
        c->always_reply = false;
    }
    Logger::info("OSC: {} disconnected{}.", w.label, had_token ? "; its API token is forgotten" : "");
    return "its session is reset";
}

std::string Dispatcher::reply_port(const Who& w, const Message& m) {
    if (w.transport == Transport::tcp)
        return refuse(w, m.address, "error",
                      "/liveplay/replyPort is for UDP: a TCP client's replies come back on its connection");
    const std::string usage = "/liveplay/replyPort takes one number: the UDP port to answer on (1-65535), "
                              "or 0 for the port this client sends from";
    if (m.args.size() != 1) return refuse(w, m.address, "error", usage);
    const Arg& a = m.args[0];
    if (a.type != 'i' && a.type != 'h' && a.type != 'f' && a.type != 'd') return refuse(w, m.address, "error", usage);
    const double v = a.number();
    if (!std::isfinite(v) || v < 0 || v > 65535 || v != std::floor(v)) return refuse(w, m.address, "error", usage);
    const auto port = static_cast<std::uint16_t>(v);
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(w.id);
        if (!c) return "the client has gone";
        c->reply_port = port;
    }
    return port ? std::format("replies now go to port {}", port) : "replies go back to the port it sends from";
}

std::string Dispatcher::always_reply(const Who& w, const Message& m) {
    const std::optional<bool> on = m.args.size() == 1 ? as_bool(m.args[0]) : std::nullopt;
    if (!on)
        return refuse(w, m.address, "error",
                      "/liveplay/alwaysReply takes 1 (answer \"ok\" to every command too) or 0 (only errors)");
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(w.id);
        if (!c) return "the client has gone";
        c->always_reply = *on;
    }
    // Turned on, it says so: the first "ok" this client gets.
    if (*on) return reply(w, m.address, reply_message(m.address, "ok", nlohmann::json{{"alwaysReply", true}}));
    return "only errors are answered now";
}

std::optional<std::string> Dispatcher::login_refuses(const Who& w) {
    if (!api_.auth_required()) return std::nullopt;
    if (w.token.empty()) return "LivePlay's login is on: send /liveplay/connect with an API token first";
    const std::optional<bool> api_token = api_.token_is_api(w.token);
    if (api_token && *api_token) return std::nullopt;
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(w.id);
        if (c && c->token == w.token) c->token.clear();
    }
    Logger::info("OSC: {} is no longer connected: its API token is not valid any more.", w.label);
    return "the API token this client connected with is no longer valid: connect again";
}

std::string Dispatcher::reply(const Who& w, std::string_view sent, const Message& m) {
    std::string bytes = liveplay::osc::encode(m);
    if (w.transport == Transport::udp && bytes.size() > kMaxUdpReply)
        return refuse(w, sent, "error",
                      std::format("the answer is {} bytes, more than LivePlay sends in one UDP packet ({}): "
                                  "ask over TCP", bytes.size(), kMaxUdpReply));
    send_(w.id, std::move(bytes));
    return "sent " + m.address;
}

std::string Dispatcher::refuse(const Who& w, std::string_view sent, std::string_view status, std::string message,
                               int http) {
    const auto now = Clock::now();
    bool within = false, log_now = false;
    std::uint64_t unsent = 0;
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(w.id);
        if (!c) return "the client has gone";
        within = shared_.clients.take_error(*c, now);
        if (!within && now - c->suppressed_logged >= kLogRefusalsEvery) {
            log_now = true;
            unsent  = c->suppressed_unlogged;
            c->suppressed_unlogged = 0;
            c->suppressed_logged   = now;
        }
    }
    if (!within) {
        ++shared_.counters.errors_suppressed;
        if (log_now)
            Logger::warn("OSC: {} is being refused more than 20 times a second; {} refusal(s) not sent.",
                         w.label, unsent);
        return std::format("{} (not sent: over 20 a second): {}", status, message);
    }
    std::string bytes = liveplay::osc::encode(error_message(sent, status, message, http));
    // Only an absurdly long address makes an error this big; it isn't worth
    // a reply that would arrive in pieces.
    if (w.transport == Transport::udp && bytes.size() > kMaxUdpReply)
        return std::format("{} (not sent: too big for UDP): {}", status, message);
    send_(w.id, std::move(bytes));
    return std::format("{}: {}", status, message);
}

} // namespace liveplay::plugins::osc

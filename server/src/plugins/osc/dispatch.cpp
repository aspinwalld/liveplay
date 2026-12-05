// =============================================================================
// plugins/osc/dispatch.cpp — see dispatch.hpp
// =============================================================================
#include "dispatch.hpp"

#include "replies.hpp"

#include "liveplay/logger.hpp"

#include <cmath>
#include <format>
#include <utility>

namespace liveplay::plugins::osc {

namespace {

using liveplay::osc::Arg;
using liveplay::osc::Message;

constexpr auto kLogRefusalsEvery = std::chrono::minutes{1};

} // namespace

Dispatcher::Dispatcher(ApiClient& api, Shared& shared, Send send)
    : api_(api), shared_(shared), send_(std::move(send)), lanes_(4, 1024) {}

Dispatcher::~Dispatcher() { stop(); }

void Dispatcher::stop() { lanes_.stop(); }

void Dispatcher::post(ClientId id, Message m) {
    if (!lanes_.post(id, [this, id, m = std::move(m)] { handle(id, m); })) ++shared_.counters.lane_drops;
}

std::optional<Dispatcher::Who> Dispatcher::who(ClientId id) const {
    std::lock_guard lk{shared_.mutex};
    const Client* c = shared_.clients.find(id);
    if (!c) return std::nullopt;
    return Who{c->id, c->transport, c->role, c->token, c->label()};
}

void Dispatcher::handle(ClientId id, const Message& m) {
    const auto w = who(id);
    if (!w) return;   // expired or closed while it waited
    const std::string& a = m.address;
    std::string outcome;
    if (a == "/liveplay/ping")            outcome = ping(*w, m);
    else if (a == "/liveplay/version")    outcome = version(*w, m);
    else if (a == "/liveplay/connect")    outcome = connect(*w, m);
    else if (a == "/liveplay/disconnect") outcome = disconnect(*w);
    else if (a == "/liveplay/replyPort")  outcome = reply_port(*w, m);
    else outcome = refuse(*w, a, "error", "LivePlay has no OSC address " + a);
    // The connect's argument is a token: it is never logged.
    Logger::debug("OSC: {} {}{} -> {}", w->label, a, a == "/liveplay/connect" ? " (token not logged)" : "",
                  outcome);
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
        c->reply_port = 0;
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

std::string Dispatcher::refuse(const Who& w, std::string_view sent, std::string_view status, std::string message) {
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
    std::string bytes = liveplay::osc::encode(error_message(sent, status, message));
    // Only an absurdly long address makes an error this big; it isn't worth
    // a reply that would arrive in pieces.
    if (w.transport == Transport::udp && bytes.size() > kMaxUdpReply)
        return std::format("{} (not sent: too big for UDP): {}", status, message);
    send_(w.id, std::move(bytes));
    return std::format("{}: {}", status, message);
}

} // namespace liveplay::plugins::osc

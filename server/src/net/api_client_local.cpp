// =============================================================================
// net/api_client_local.cpp — see api_client_local.hpp
// =============================================================================
#include "liveplay/net/api_client_local.hpp"

#include "liveplay/core/user_store.hpp"
#include "liveplay/logger.hpp"
#include "liveplay/net/control_server.hpp"

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <mutex>
#include <utility>
#include <vector>

namespace liveplay::net {

using json = nlohmann::json;

namespace {

// Connections kept open between requests, at most this many. One per plugin
// thread that calls at once is all that can be in use; more would only be
// sockets waiting for Crow to close them.
constexpr std::size_t kMaxIdle = 8;

// A kept connection unused for this long is closed rather than reused. Crow
// closes an idle connection after 5 s, and a request sent down a socket that
// Crow is closing at that moment fails — with no way to tell whether it ran,
// so it can't be sent again. Well inside 5 s, that never happens.
constexpr auto kIdleLimit = std::chrono::seconds{2};

// Where to reach a server bound to `bind`: a wildcard is answered on loopback,
// and an address of one interface only on that address.
std::string reachable_host(const std::string& bind) {
    if (bind.empty() || bind == "0.0.0.0") return "127.0.0.1";
    if (bind == "::" || bind == "[::]")    return "::1";
    if (bind.size() > 2 && bind.front() == '[' && bind.back() == ']')
        return bind.substr(1, bind.size() - 2);
    return bind;
}

// A request target is sent as it is given (httplib's own path encoding is
// off, so a path the caller already percent-encoded isn't encoded twice).
// What can't appear in a request line is refused rather than sent broken.
bool sendable_target(std::string_view path) {
    if (path.empty() || path.front() != '/') return false;
    return std::all_of(path.begin(), path.end(), [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return c > 0x20 && c < 0x7F;
    });
}

// Never thrown on: a name cut mid-character is replaced, not an exception.
std::string dump(const json& j) {
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

// A body that is JSON is handed over parsed; anything else (a file, a plain
// error page) as a string; nothing as null.
json body_of(const std::string& text) {
    if (text.empty()) return nullptr;
    json parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded()) return text;
    return parsed;
}

struct Registration {
    ControlServer* server;
    std::uint64_t  id;
};

} // namespace

struct LocalApiClient::Pool {
    std::string               host;
    int                       port = 0;
    std::string               endpoint;
    std::chrono::milliseconds timeout{};

    struct Idle {
        std::unique_ptr<httplib::Client>      client;
        std::chrono::steady_clock::time_point since;
    };
    std::mutex        mutex;
    std::vector<Idle> idle;

    std::unique_ptr<httplib::Client> take() {
        std::vector<Idle> stale;   // closed outside the lock
        std::unique_ptr<httplib::Client> found;
        {
            std::lock_guard lk{mutex};
            const auto now = std::chrono::steady_clock::now();
            for (auto it = idle.begin(); it != idle.end();) {
                if (now - it->since >= kIdleLimit) {
                    stale.push_back(std::move(*it));
                    it = idle.erase(it);
                } else {
                    ++it;
                }
            }
            if (!idle.empty()) {
                found = std::move(idle.back().client);
                idle.pop_back();
            }
        }
        if (found) return found;
        auto c = std::make_unique<httplib::Client>(host, port);
        c->set_keep_alive(true);
        c->set_path_encode(false);
        c->set_connection_timeout(timeout);
        c->set_read_timeout(timeout);
        c->set_write_timeout(timeout);
        return c;
    }

    // Only after a request that got an answer: a connection that failed is
    // dropped, never handed to the next caller.
    void give_back(std::unique_ptr<httplib::Client> c) {
        std::lock_guard lk{mutex};
        if (idle.size() < kMaxIdle) idle.push_back({std::move(c), std::chrono::steady_clock::now()});
    }
};

LocalApiClient::LocalApiClient(ControlServer& server, core::UserStore& users,
                               const std::string& bind_address, std::uint16_t port,
                               std::string principal, std::chrono::milliseconds timeout)
    : server_(server), users_(users), principal_(std::move(principal)),
      service_token_(users.issue_service_token(principal_)),
      pool_(std::make_unique<Pool>()) {
    pool_->host     = reachable_host(bind_address);
    pool_->port     = port;
    pool_->timeout  = timeout;
    pool_->endpoint = (pool_->host.find(':') != std::string::npos
                           ? "[" + pool_->host + "]" : pool_->host) +
                      ":" + std::to_string(port);
    if (service_token_.empty())
        Logger::error("No credential could be issued for '{}': with the login on, service "
                      "plugins will be refused.", principal_);
    Logger::info("Service plugins reach the API at {} as '{}'.", pool_->endpoint, principal_);
}

LocalApiClient::~LocalApiClient() = default;

const std::string& LocalApiClient::endpoint() const { return pool_->endpoint; }

plugins::ApiResponse LocalApiClient::request(std::string_view method, std::string_view path,
                                             const json* body, std::string_view bearer,
                                             std::optional<std::chrono::milliseconds> timeout) {
    if (!sendable_target(path))
        return {0, nullptr, "a request path must start with '/' and have no spaces, control "
                            "characters or unencoded non-ASCII characters"};
    std::string verb{method};
    std::transform(verb.begin(), verb.end(), verb.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    if (verb != "GET" && verb != "POST" && verb != "PUT" && verb != "PATCH" && verb != "DELETE")
        return {0, nullptr, "unsupported method '" + verb + "'"};

    // A client's own token when the plugin names one; otherwise its own
    // credential, and only when the server asks for one (§3.9).
    httplib::Headers headers;
    const std::string credential = !bearer.empty()          ? std::string{bearer}
                                   : users_.auth_required() ? service_token_
                                                            : std::string{};
    if (!credential.empty()) headers.emplace("Authorization", "Bearer " + credential);

    const std::string target{path};
    const std::string payload = body ? dump(*body) : std::string{};
    constexpr const char* kJson = "application/json";

    auto client = pool_->take();
    // Set on every request: a kept connection may last have waited longer
    // (or shorter) for someone else. Connecting to this server stays at the
    // client's own limit: it is on this machine, so a slow connect is no
    // connect at all.
    const auto wait = timeout && timeout->count() > 0 ? *timeout : pool_->timeout;
    client->set_read_timeout(wait);
    client->set_write_timeout(wait);
    httplib::Result res;
    if (verb == "GET")         res = client->Get(target, headers);
    else if (verb == "POST")   res = client->Post(target, headers, payload, kJson);
    else if (verb == "PUT")    res = client->Put(target, headers, payload, kJson);
    else if (verb == "PATCH")  res = client->Patch(target, headers, payload, kJson);
    else if (body)             res = client->Delete(target, headers, payload, kJson);
    else                       res = client->Delete(target, headers);

    // No answer: the request may or may not have run, so it is reported, not
    // sent again.
    if (!res)
        return {0, nullptr, "the control server at " + pool_->endpoint + " did not answer (" +
                                httplib::to_string(res.error()) + "; the limit was " +
                                std::to_string(wait.count()) + " ms)"};
    plugins::ApiResponse out;
    out.status = res->status;
    out.body   = body_of(res->body);
    pool_->give_back(std::move(client));
    return out;
}

plugins::ApiResponse LocalApiClient::command(const json& ws_message, std::string_view bearer) {
    const std::string credential = !bearer.empty() ? std::string{bearer} : service_token_;
    const auto outcome = server_.run_command(dump(ws_message), credential, principal_);
    return {outcome.status, body_of(outcome.reply), {}};
}

plugins::FrameSubscription LocalApiClient::on_frame(std::function<void(std::string frame)> cb) {
    if (!cb) return {nullptr, [](void*) {}};
    // Allocated before the session exists, so nothing can leave a session
    // registered with no handle to remove it.
    auto reg = std::make_unique<Registration>(Registration{&server_, 0});
    reg->id  = server_.add_virtual_session(principal_, service_token_, std::move(cb));
    return {reg.release(), [](void* p) {
                std::unique_ptr<Registration> r{static_cast<Registration*>(p)};
                r->server->remove_virtual_session(r->id);
            }};
}

bool LocalApiClient::auth_required() { return users_.auth_required(); }

std::optional<bool> LocalApiClient::token_is_api(std::string_view bearer) {
    if (bearer.empty()) return std::nullopt;
    const auto principal = users_.verify_token(std::string{bearer});
    if (!principal) return std::nullopt;
    return principal->is_api();
}

} // namespace liveplay::net

#pragma once
// =============================================================================
// liveplay/net/api_client_local.hpp — the ApiClient service plugins are given
// -----------------------------------------------------------------------------
// A service plugin's only window onto LivePlay (plugins/service.hpp, D-01),
// built from the server's own front door:
//
//   request()   a real HTTP request over loopback to the control server, so
//               AuthGuard admits it, refuses it, and masks its answer exactly
//               as it would a request from the LAN. Crow's in-process
//               handle_full() skips middleware, which is why this is not that.
//   command()   ControlServer::run_command: a WebSocket command without a
//               socket, with the credential checked as a handshake checks it.
//   on_frame()  a ControlServer virtual session: the frames a socket gets.
//
// With the login on, the plugin acts as an in-memory service principal (an API
// token that only this process knows; UserStore::issue_service_token), unless
// a call names a client's own token. With it off, nothing is sent: the server
// asks for nothing (docs/osc/OSC_DEV_GUIDE.md §3.9).
// =============================================================================
#include "liveplay/plugins/service.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace liveplay::core { class UserStore; }

namespace liveplay::net {

class ControlServer;

class LocalApiClient final : public plugins::ApiClient {
public:
    // `bind_address` and `port` are where the control server listens. A
    // wildcard bind ("0.0.0.0", "::" or empty) is reached on loopback; any
    // other address is used as it is, since a server bound to one interface
    // does not answer on 127.0.0.1. `principal` names the service principal
    // in the log and wherever the API reports who made a change. `timeout` is
    // how long a request waits for its answer when its caller names no other.
    LocalApiClient(ControlServer& server, core::UserStore& users,
                   const std::string& bind_address, std::uint16_t port,
                   std::string principal,
                   std::chrono::milliseconds timeout = std::chrono::seconds{2});
    ~LocalApiClient() override;

    LocalApiClient(const LocalApiClient&)            = delete;
    LocalApiClient& operator=(const LocalApiClient&) = delete;

    plugins::ApiResponse request(std::string_view method, std::string_view path,
                                 const nlohmann::json* body = nullptr,
                                 std::string_view bearer = {},
                                 std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;
    plugins::ApiResponse command(const nlohmann::json& ws_message,
                                 std::string_view bearer = {}) override;
    plugins::FrameSubscription on_frame(std::function<void(std::string frame)> cb) override;
    bool                 auth_required() override;
    std::optional<bool>  token_is_api(std::string_view bearer) override;

    // Where requests go, for the log: "127.0.0.1:4480".
    const std::string& endpoint() const;

private:
    // The HTTP connections, kept open between requests. Behind a pointer so
    // httplib.h stays out of every file that includes this one.
    struct Pool;

    ControlServer&        server_;
    core::UserStore&      users_;
    const std::string     principal_;
    const std::string     service_token_;   // never logged
    std::unique_ptr<Pool> pool_;
};

} // namespace liveplay::net

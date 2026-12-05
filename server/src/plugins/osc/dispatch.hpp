#pragma once
// =============================================================================
// plugins/osc/dispatch.hpp — what the OSC interface does with a message
// -----------------------------------------------------------------------------
// Each message runs on its client's lane (lanes.hpp), off the I/O thread, so
// it may call the API and wait for it. This is where who-may-do-what is
// decided (docs/osc/OSC_DEV_GUIDE.md §3.9):
//   * with the login off, an admitted client acts as an operator would;
//   * with it on, a client must first send /liveplay/connect with an API
//     token (D-28), which is checked again on every message that needs it,
//     so a revoked token stops working at once;
//   * a client the allow-list admits as "read" may read and keep its session
//     (ping, connect, replyPort), nothing else.
//
// WP5 answers the session addresses: /liveplay/ping, /version, /connect,
// /disconnect and /replyPort. Every other address is answered as unknown until
// the address map (WP6) knows it.
// =============================================================================
#include "lanes.hpp"
#include "shared.hpp"

#include "liveplay/osc/codec.hpp"
#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace liveplay::plugins::osc {

class Dispatcher {
public:
    // Hands one OSC packet to the network layer for a client (Net::send).
    using Send = std::function<void(ClientId, std::string packet)>;

    Dispatcher(ApiClient& api, Shared& shared, Send send);
    ~Dispatcher();   // stop()

    Dispatcher(const Dispatcher&)            = delete;
    Dispatcher& operator=(const Dispatcher&) = delete;

    // From the I/O thread: queues the message on its client's lane. Never
    // blocks; a full lane drops it (counted).
    void post(ClientId id, liveplay::osc::Message m);

    // Drops what is queued and joins the lanes' threads; a message being
    // handled finishes first (at most an API call's timeout). Idempotent.
    void stop();

private:
    // A client as one message sees it, copied under the lock.
    struct Who {
        ClientId    id = 0;
        Transport   transport = Transport::udp;
        Role        role = Role::control;
        std::string token;
        std::string label;
    };
    std::optional<Who> who(ClientId id) const;

    // Each handler returns what happened, for the debug log.
    void        handle(ClientId id, const liveplay::osc::Message& m);
    std::string ping(const Who& w, const liveplay::osc::Message& m);
    std::string version(const Who& w, const liveplay::osc::Message& m);
    std::string connect(const Who& w, const liveplay::osc::Message& m);
    std::string disconnect(const Who& w);
    std::string reply_port(const Who& w, const liveplay::osc::Message& m);

    // nullopt when the login lets this client act; otherwise why not. With
    // the login on, its token is checked with the server each time.
    std::optional<std::string> login_refuses(const Who& w);

    // A packet back to the client. One too big for UDP becomes an error that
    // says to use TCP. Returns what was sent, for the log.
    std::string reply(const Who& w, std::string_view sent, const liveplay::osc::Message& m);
    // /liveplay/reply/<address> with status "error" or "denied", within the
    // client's error budget (20 a second): past it, counted and not sent.
    std::string refuse(const Who& w, std::string_view sent, std::string_view status, std::string message);

    ApiClient& api_;
    Shared&    shared_;
    Send       send_;
    LanePool   lanes_;

    std::mutex  version_mutex_;
    std::string version_;   // the server's, read once
};

} // namespace liveplay::plugins::osc

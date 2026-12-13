#pragma once
// =============================================================================
// plugins/osc/clients.hpp — who is talking to the OSC interface
// -----------------------------------------------------------------------------
// One entry per OSC client: a UDP client is its source ip:port, a TCP client
// its connection (docs/osc/OSC_OVERVIEW.md, Transport and connections). The
// table admits only what the allow-list admits (settings.hpp), never more than
// maxClients at once, and forgets a UDP client `leaseSeconds` after the last
// packet it sent (D-09); a TCP client lasts as long as its connection.
//
// No sockets and no clock of its own: the time is passed in, so the lease
// rules are tested with a clock the test drives (tests/osc_clients_test.cpp).
// Not thread-safe: the plugin holds its one state lock around every call.
// =============================================================================
#include "settings.hpp"

#include <asio/ip/address.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace liveplay::plugins::osc {

using Clock    = std::chrono::steady_clock;
using ClientId = std::uint64_t;

enum class Transport { udp, tcp };

// Error replies a client may be sent: 20 a second, and a burst of 20 (§3.4).
inline constexpr double kErrorsPerSecond = 20.0;
inline constexpr double kErrorBurst      = 20.0;

struct Client {
    ClientId          id = 0;
    Transport         transport = Transport::udp;
    asio::ip::address ip;              // unmapped
    std::uint16_t     port = 0;        // the port it sends from
    Role              role = Role::control;
    std::uint16_t     reply_port = 0;  // UDP: where replies go; 0 = `port` (/liveplay/replyPort)
    std::string       token;           // the API token it connected with; never logged
    bool              always_reply = false;   // /liveplay/alwaysReply 1: "ok" for commands too
    // /liveplay/bundles and /liveplay/booleans; unset, a destination merged
    // into it decides (subs.hpp), else no bundles and 1/0.
    std::optional<bool> bundles;
    std::optional<bool> booleans_tf;
    std::string       framing;         // TCP: "slip" or "lengthPrefix" once it has spoken
    Clock::time_point admitted{};
    Clock::time_point last_seen{};
    std::uint64_t     packets_in  = 0;
    std::uint64_t     packets_out = 0;
    // The error budget.
    double            error_tokens = kErrorBurst;
    Clock::time_point error_refill{};
    std::uint64_t     errors_suppressed = 0;
    std::uint64_t     suppressed_unlogged = 0;
    Clock::time_point suppressed_logged{};
    Clock::time_point connect_refusal_logged{};

    // "udp 127.0.0.1:53000", "tcp [::1]:61000": for the log and the status.
    std::string label() const;
    // Where its replies go: "127.0.0.1:9000".
    std::string reply_to() const;
};

// "1.2.3.4:5" or "[::1]:5".
std::string endpoint_text(const asio::ip::address& ip, std::uint16_t port);

class ClientTable {
public:
    // The allow-list, the cap and the lease. Returns the clients the new
    // allow-list no longer admits, removed from the table (the caller closes
    // their connections); the others take the role it now gives them. A lower
    // maxClients drops nobody: new clients wait until there is room.
    std::vector<Client> set_rules(std::vector<AllowEntry> allow, int max_clients,
                                  std::chrono::seconds lease);

    // The role the allow-list gives an (unmapped) address, or nullopt.
    std::optional<Role> admits(const asio::ip::address& ip) const;

    // The UDP client sending from ip:port, or nullptr.
    Client* find_udp(const asio::ip::address& ip, std::uint16_t port);
    Client* find(ClientId id);
    const Client* find(ClientId id) const;

    // A new client, admitted with `role`; nullptr when maxClients are
    // already here. A UDP source already in the table is returned as it is.
    Client* add(Transport t, const asio::ip::address& ip, std::uint16_t port, Role role,
                Clock::time_point now);

    // A packet arrived from it: its lease starts again.
    void touch(Client& c, Clock::time_point now);

    // Removes it; returns it, or nullopt when it wasn't there.
    std::optional<Client> remove(ClientId id);

    // Removes every UDP client whose lease ran out by `now` (`lease` after its
    // last packet), and returns them.
    std::vector<Client> expire(Clock::time_point now);

    // How long until a UDP client's lease runs out (zero once it has);
    // nullopt for TCP, whose lease is its connection.
    std::optional<Clock::duration> lease_left(const Client& c, Clock::time_point now) const;

    // Spends one error reply from the client's budget. False when the budget
    // is empty: the error is not sent, and is counted as suppressed.
    bool take_error(Client& c, Clock::time_point now);

    // Every UDP client is removed (the UDP socket closed for good).
    std::vector<Client> remove_all(Transport t);

    std::size_t size() const { return clients_.size(); }
    const std::map<ClientId, Client>& all() const { return clients_; }
    int max_clients() const { return max_clients_; }
    std::chrono::seconds lease() const { return lease_; }

private:
    std::map<ClientId, Client> clients_;
    std::map<std::pair<asio::ip::address, std::uint16_t>, ClientId> udp_;
    std::vector<AllowEntry> allow_;
    int                     max_clients_ = 32;
    std::chrono::seconds    lease_{30};
    ClientId                next_id_ = 1;   // ids are never reused
};

} // namespace liveplay::plugins::osc

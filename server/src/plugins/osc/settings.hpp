#pragma once
// =============================================================================
// plugins/osc/settings.hpp — the OSC plugin's settings, and who they admit
// -----------------------------------------------------------------------------
// start() and apply_config() hand the plugin liveplay.json's `osc` object
// already validated, complete and canonical (docs/osc/OSC_DEV_GUIDE.md §4,
// §7): every member present, CIDRs as networks, an empty `bind` replaced by the
// server's own. This file turns it into the values the network layer uses, and
// holds the allow-list rule (D-13, D-29):
//   * no entries: this computer only (loopback, IPv4 or IPv6), with control;
//   * otherwise the most specific entry that contains the address decides its
//     role, so "192.168.1.0/24 read" beside "192.168.1.40/32 control" lets
//     the one desk control and the rest of the subnet read. Loopback is then
//     admitted only if an entry contains it.
// =============================================================================
#include <asio/ip/address.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liveplay::plugins::osc {

enum class Role { control, read };
std::string_view role_name(Role r);

struct Network {
    asio::ip::address address;   // the network's own address: no bits set past the prefix
    unsigned          prefix = 0;
    // `a` must already be unmapped (see unmapped()). A v4 network never
    // contains a v6 address, nor the other way round.
    bool contains(const asio::ip::address& a) const;
};

struct AllowEntry {
    Network     network;
    Role        role = Role::control;
    std::string text;   // as stored ("10.0.0.20/32"), for the log
};

// "10.0.0.0/8", "fd00::/8" or a bare address (a /32 or /128). nullopt when it
// isn't one.
std::optional<Network> parse_network(std::string_view text);

// An IPv4 address carried in IPv6 (::ffff:a.b.c.d, what a dual-stack socket
// reports for an IPv4 sender) as the IPv4 address; anything else unchanged.
asio::ip::address unmapped(const asio::ip::address& a);

// The role `a` (unmapped) is admitted with, or nullopt when it isn't.
std::optional<Role> admit(const std::vector<AllowEntry>& allow, const asio::ip::address& a);

struct Settings {
    bool          enabled = false;
    std::uint16_t port    = 4482;
    std::string   bind    = "0.0.0.0";
    bool          udp     = true;
    bool          tcp     = true;
    std::vector<AllowEntry> allow;
    int           lease_seconds           = 30;
    int           max_clients             = 32;
    int           max_patterns_per_client = 256;      // WP8
    long long     client_bytes_per_second = 262144;   // WP8
    nlohmann::json destinations = nlohmann::json::array();   // WP8

    // From the object the plugin is handed. Throws std::invalid_argument,
    // naming the member, for a value it can't use: that object was validated
    // by ServerConfig, so only a bug (or a member this build doesn't know the
    // shape of) gets here, and the throw reports it rather than guessing.
    static Settings from_json(const nlohmann::json& j);

    // Whether going from `a` to `b` means reopening the UDP socket / the TCP
    // listener (their address or whether they are wanted changed).
    static bool same_udp(const Settings& a, const Settings& b);
    static bool same_tcp(const Settings& a, const Settings& b);
};

} // namespace liveplay::plugins::osc

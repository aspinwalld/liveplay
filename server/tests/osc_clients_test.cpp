// ============================================================================
// osc_clients_test.cpp — standalone assertions for the OSC plugin's client
// table and settings (server/src/plugins/osc/clients.hpp, settings.hpp).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned (docs/osc/OSC_DEV_GUIDE.md §3.7, §3.9, §7; D-09, D-13, D-29):
//   * the allow-list: empty admits this computer only; otherwise the most
//     specific entry decides the role, and loopback is not implied;
//   * IPv4 senders on a dual-stack socket are judged as IPv4;
//   * at most maxClients at once; a lower cap drops nobody;
//   * a UDP client is forgotten exactly leaseSeconds after its last packet,
//     on a clock this test drives; a TCP client never is;
//   * a new allow-list forgets the clients it no longer admits and re-roles
//     the rest;
//   * error replies: a burst of 20, then 20 a second.
// ============================================================================
#include "clients.hpp"
#include "settings.hpp"

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>

using namespace liveplay::plugins::osc;
using namespace std::chrono_literals;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

static asio::ip::address ip(const char* text) { return unmapped(asio::ip::make_address(text)); }

static AllowEntry entry(const char* cidr, Role role) {
    AllowEntry e;
    e.text    = cidr;
    e.network = *parse_network(cidr);
    e.role    = role;
    return e;
}

static std::string role_text(std::optional<Role> r) { return r ? std::string{role_name(*r)} : "refused"; }

static nlohmann::json settings_json() {
    return {
        {"enabled", true}, {"port", 4482}, {"bind", "127.0.0.1"}, {"udp", true}, {"tcp", true},
        {"allow", nlohmann::json::array({{{"cidr", "192.168.1.0/24"}, {"role", "read"}}})},
        {"leaseSeconds", 30}, {"maxClients", 32}, {"maxPatternsPerClient", 256},
        {"clientBytesPerSecond", 262144}, {"destinations", nlohmann::json::array()},
    };
}

int main() {
    // ---- Networks ------------------------------------------------------------
    {
        const auto a = parse_network("10.0.0.0/8");
        check("a v4 network parses", a && a->address == ip("10.0.0.0") && a->prefix == 8);
        const auto b = parse_network("10.0.0.20");
        check("a bare v4 address is a /32", b && b->prefix == 32);
        const auto c = parse_network("fd00::/8");
        check("a v6 network parses", c && c->address.is_v6() && c->prefix == 8);
        const auto d = parse_network("::1");
        check("a bare v6 address is a /128", d && d->prefix == 128);
        bool none = true;
        for (const char* bad : {"10.0.0.0/33", "fd00::/129", "x", "10.0.0.0/", "10.0.0.0/8x", "", "/8", "10.0.0.0/-1"})
            none = none && !parse_network(bad);
        check("what isn't a network is refused", none);
    }
    {
        const auto net = *parse_network("192.168.1.0/24");
        check("a /24 contains its addresses", net.contains(ip("192.168.1.0")) && net.contains(ip("192.168.1.255")));
        check("...and nothing outside it", !net.contains(ip("192.168.2.1")) && !net.contains(ip("192.168.0.255")));
        const auto odd = *parse_network("10.0.0.0/13");
        check("a prefix that isn't a whole byte", odd.contains(ip("10.7.255.255")) && !odd.contains(ip("10.8.0.0")));
        const auto v6 = *parse_network("fd00::/8");
        check("a v6 network contains its addresses, not others", v6.contains(ip("fd12::5")) && !v6.contains(ip("fe80::1")));
        check("a v4 network never contains a v6 address, nor the reverse",
              !parse_network("0.0.0.0/0")->contains(ip("::1")) && !parse_network("::/0")->contains(ip("127.0.0.1")));
        check("/0 contains every address of its family",
              parse_network("0.0.0.0/0")->contains(ip("203.0.113.9")) && parse_network("::/0")->contains(ip("2001:db8::1")));
    }
    check("an IPv4 sender seen through a dual-stack socket is judged as IPv4",
          unmapped(asio::ip::make_address("::ffff:192.168.1.5")) == asio::ip::make_address("192.168.1.5") &&
          unmapped(asio::ip::make_address("::1")).is_v6());

    // ---- The allow-list --------------------------------------------------------
    {
        const std::vector<AllowEntry> none;
        check("no entries: loopback is admitted, with control",
              admit(none, ip("127.0.0.1")) == Role::control && admit(none, ip("127.5.6.7")) == Role::control &&
              admit(none, ip("::1")) == Role::control && admit(none, ip("::ffff:127.0.0.1")) == Role::control);
        check("no entries: nothing else is", !admit(none, ip("192.168.1.5")) && !admit(none, ip("fd00::1")),
              role_text(admit(none, ip("192.168.1.5"))));
    }
    {
        const std::vector<AllowEntry> list{entry("192.168.1.0/24", Role::read), entry("192.168.1.40/32", Role::control)};
        const std::vector<AllowEntry> reversed{list[1], list[0]};
        check("the most specific entry decides: the desk controls",
              admit(list, ip("192.168.1.40")) == Role::control && admit(reversed, ip("192.168.1.40")) == Role::control);
        check("...and the rest of the subnet reads",
              admit(list, ip("192.168.1.41")) == Role::read && admit(reversed, ip("192.168.1.41")) == Role::read);
        check("with entries, loopback is not admitted unless one contains it",
              !admit(list, ip("127.0.0.1")) && !admit(list, ip("::1")), role_text(admit(list, ip("127.0.0.1"))));
        check("an address no entry contains is refused", !admit(list, ip("10.0.0.1")));
        const std::vector<AllowEntry> wide{entry("0.0.0.0/0", Role::read), entry("127.0.0.1/32", Role::control)};
        check("a catch-all beside a narrower entry", admit(wide, ip("8.8.8.8")) == Role::read &&
                                                     admit(wide, ip("127.0.0.1")) == Role::control &&
                                                     !admit(wide, ip("::1")));
    }

    // ---- The table: the cap ----------------------------------------------------------
    const Clock::time_point t0 = Clock::time_point{} + 1h;
    {
        ClientTable t;
        t.set_rules({}, 2, 30s);
        Client* a = t.add(Transport::udp, ip("127.0.0.1"), 5000, Role::control, t0);
        Client* again = t.add(Transport::udp, ip("127.0.0.1"), 5000, Role::control, t0);
        check("a UDP client is its source ip:port: the same source is the same client",
              a && again == a && t.size() == 1);
        Client* b = t.add(Transport::udp, ip("127.0.0.1"), 5001, Role::control, t0);
        check("another port on the same host is another client", b && b->id != a->id && t.size() == 2);
        check("past maxClients, a new client is turned away (UDP or TCP)",
              !t.add(Transport::udp, ip("127.0.0.1"), 5002, Role::control, t0) &&
              !t.add(Transport::tcp, ip("127.0.0.1"), 6000, Role::control, t0) && t.size() == 2);
        const ClientId first = a->id;
        check("a removed client frees its place", t.remove(first).has_value() && !t.find(first) &&
                                                  !t.find_udp(ip("127.0.0.1"), 5000));
        Client* c = t.add(Transport::tcp, ip("127.0.0.1"), 6000, Role::control, t0);
        check("...and ids are never reused", c && c->id > b->id, c ? std::to_string(c->id) : "none");
        t.add(Transport::udp, ip("127.0.0.1"), 5003, Role::control, t0);
        const auto gone = t.set_rules({}, 1, 30s);
        check("a lower cap drops nobody", gone.empty() && t.size() == 2);
        check("...but admits nobody new until there is room",
              !t.add(Transport::udp, ip("127.0.0.1"), 5004, Role::control, t0));
    }

    // ---- The table: the lease ----------------------------------------------------------
    {
        ClientTable t;
        t.set_rules({}, 32, 30s);
        const ClientId u = t.add(Transport::udp, ip("127.0.0.1"), 5000, Role::control, t0)->id;
        const ClientId k = t.add(Transport::tcp, ip("127.0.0.1"), 6000, Role::control, t0)->id;
        check("a UDP client's lease is the lease, from its last packet",
              t.lease_left(*t.find(u), t0 + 10s) == std::optional<Clock::duration>{20s});
        check("a TCP client has no lease: its connection is", !t.lease_left(*t.find(k), t0).has_value());
        check("a millisecond before the lease runs out, it is kept",
              t.expire(t0 + 30s - 1ms).empty() && t.find(u));
        t.touch(*t.find(u), t0 + 20s);
        check("a packet renews the lease", t.expire(t0 + 49s).empty() && t.find(u));
        check("going back in time never shortens it", (t.touch(*t.find(u), t0 + 5s), t.expire(t0 + 49s).empty()));
        const auto gone = t.expire(t0 + 50s);
        check("the lease after the last packet, it is forgotten", gone.size() == 1 && gone[0].id == u && !t.find(u) &&
                                                                  !t.find_udp(ip("127.0.0.1"), 5000));
        check("a TCP client outlives any lease", t.expire(t0 + 24h).empty() && t.find(k));
        const ClientId v = t.add(Transport::udp, ip("127.0.0.1"), 5001, Role::control, t0 + 60s)->id;
        t.set_rules({}, 32, 5s);
        check("a shorter lease applies to clients already here",
              t.expire(t0 + 64s).empty() && t.expire(t0 + 65s).size() == 1 && !t.find(v));
    }

    // ---- The table: a new allow-list -----------------------------------------------------------
    {
        ClientTable t;
        t.set_rules({entry("192.168.1.0/24", Role::read)}, 32, 30s);
        const ClientId a = t.add(Transport::udp, ip("192.168.1.41"), 9000, Role::read, t0)->id;
        const ClientId b = t.add(Transport::tcp, ip("192.168.1.42"), 9001, Role::read, t0)->id;
        check("the table admits what the allow-list admits",
              t.admits(ip("192.168.1.9")) == Role::read && !t.admits(ip("127.0.0.1")));
        auto gone = t.set_rules({entry("192.168.1.0/24", Role::control)}, 32, 30s);
        check("a changed role is taken by the clients already here",
              gone.empty() && t.find(a)->role == Role::control && t.find(b)->role == Role::control);
        gone = t.set_rules({entry("192.168.1.42/32", Role::read)}, 32, 30s);
        check("a client the new list doesn't admit is forgotten, and returned for its connection to close",
              gone.size() == 1 && gone[0].id == a && !t.find(a) && !t.find_udp(ip("192.168.1.41"), 9000) &&
              t.find(b) && t.find(b)->role == Role::read);
        gone = t.remove_all(Transport::tcp);
        check("removing every TCP client", gone.size() == 1 && gone[0].id == b && t.size() == 0);
    }

    // ---- The error budget -----------------------------------------------------------------
    {
        ClientTable t;
        t.set_rules({}, 32, 30s);
        Client& c = *t.add(Transport::udp, ip("127.0.0.1"), 5000, Role::control, t0);
        int sent = 0;
        for (int k = 0; k < 25; ++k) sent += t.take_error(c, t0) ? 1 : 0;
        check("a burst of 20 errors is answered; the rest are not", sent == 20 && c.errors_suppressed == 5,
              std::to_string(sent));
        check("50 ms later, one more", t.take_error(c, t0 + 50ms) && !t.take_error(c, t0 + 50ms));
        sent = 0;
        for (int k = 0; k < 100; ++k) sent += t.take_error(c, t0 + 60s) ? 1 : 0;
        check("a long quiet spell refills the burst, no more", sent == 20, std::to_string(sent));
        sent = 0;
        for (int ms = 0; ms < 1000; ++ms) sent += t.take_error(c, t0 + 120s + std::chrono::milliseconds{ms}) ? 1 : 0;
        check("a steady flood is answered about 20 times a second, after the burst", sent >= 38 && sent <= 41,
              std::to_string(sent));
    }

    // ---- Labels -----------------------------------------------------------------------------
    {
        Client c;
        c.ip = ip("::1");
        c.port = 7000;
        c.transport = Transport::tcp;
        check("a v6 endpoint is bracketed", c.label() == "tcp [::1]:7000", c.label());
        c.ip = ip("127.0.0.1");
        c.transport = Transport::udp;
        c.reply_port = 9000;
        check("a UDP client's replies go to its replyPort", c.reply_to() == "127.0.0.1:9000" && c.label() == "udp 127.0.0.1:7000");
        c.reply_port = 0;
        check("...or back to the port it sends from", c.reply_to() == "127.0.0.1:7000");
    }

    // ---- Settings -----------------------------------------------------------------------------
    {
        const auto s = Settings::from_json(settings_json());
        check("the settings it is handed are read", s.enabled && s.port == 4482 && s.bind == "127.0.0.1" &&
              s.allow.size() == 1 && s.allow[0].role == Role::read && s.lease_seconds == 30 && s.max_clients == 32);
        auto bad = settings_json();
        bad.erase("leaseSeconds");
        std::string why;
        try { Settings::from_json(bad); } catch (const std::invalid_argument& e) { why = e.what(); }
        check("a missing member is refused, by name", why.find("osc.leaseSeconds") != std::string::npos, why);
        bad = settings_json();
        bad["allow"][0]["role"] = "admin";
        why.clear();
        try { Settings::from_json(bad); } catch (const std::invalid_argument& e) { why = e.what(); }
        check("a role that isn't one is refused, by path", why.find("osc.allow[0].role") != std::string::npos, why);

        Settings a = s, b = s;
        check("the same settings keep both sockets", Settings::same_udp(a, b) && Settings::same_tcp(a, b));
        b.port = 4483;
        check("a new port reopens both", !Settings::same_udp(a, b) && !Settings::same_tcp(a, b));
        b = s;
        b.udp = false;
        check("UDP turned off reopens UDP only", !Settings::same_udp(a, b) && Settings::same_tcp(a, b));
        b = s;
        b.bind = "0.0.0.0";
        check("a new address reopens both", !Settings::same_udp(a, b) && !Settings::same_tcp(a, b));
        a.enabled = b.enabled = false;
        a.port = 1;
        check("while OSC is off, nothing about the sockets matters", Settings::same_udp(a, b) && Settings::same_tcp(a, b));
        b = s;
        b.lease_seconds = 5;
        b.allow.clear();
        check("a lease or allow-list change reopens nothing", Settings::same_udp(s, b) && Settings::same_tcp(s, b));
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}

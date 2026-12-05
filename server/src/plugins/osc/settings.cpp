// =============================================================================
// plugins/osc/settings.cpp — see settings.hpp
// =============================================================================
#include "settings.hpp"

#include <array>
#include <charconv>
#include <stdexcept>

namespace liveplay::plugins::osc {

std::string_view role_name(Role r) { return r == Role::read ? "read" : "control"; }

namespace {

// The first `prefix` bits of two equal-length byte arrays are the same.
template <std::size_t N>
bool same_prefix(const std::array<unsigned char, N>& a, const std::array<unsigned char, N>& b,
                 unsigned prefix) {
    if (prefix > N * 8) return false;
    std::size_t k = 0;
    for (; prefix >= 8; prefix -= 8, ++k)
        if (a[k] != b[k]) return false;
    if (prefix == 0) return true;
    const auto mask = static_cast<unsigned char>(0xFFu << (8 - prefix));
    return (a[k] & mask) == (b[k] & mask);
}

const nlohmann::json& member(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) throw std::invalid_argument(std::string{"osc."} + key + " is missing");
    return *it;
}

template <class T>
T number(const nlohmann::json& j, const char* key, long long lo, long long hi) {
    const auto& v = member(j, key);
    if (!v.is_number_integer() || v.get<long long>() < lo || v.get<long long>() > hi)
        throw std::invalid_argument(std::string{"osc."} + key + " is not a whole number in range");
    return static_cast<T>(v.get<long long>());
}

bool flag(const nlohmann::json& j, const char* key) {
    const auto& v = member(j, key);
    if (!v.is_boolean()) throw std::invalid_argument(std::string{"osc."} + key + " is not true or false");
    return v.get<bool>();
}

} // namespace

bool Network::contains(const asio::ip::address& a) const {
    if (address.is_v4() && a.is_v4()) return same_prefix(address.to_v4().to_bytes(), a.to_v4().to_bytes(), prefix);
    if (address.is_v6() && a.is_v6()) return same_prefix(address.to_v6().to_bytes(), a.to_v6().to_bytes(), prefix);
    return false;
}

std::optional<Network> parse_network(std::string_view text) {
    const auto slash = text.find('/');
    asio::error_code ec;
    const auto addr = asio::ip::make_address(std::string{text.substr(0, slash)}, ec);
    if (ec) return std::nullopt;
    Network n;
    n.address = unmapped(addr);
    const unsigned bits = n.address.is_v4() ? 32u : 128u;
    if (slash == std::string_view::npos) {
        n.prefix = bits;
        return n;
    }
    const auto digits = text.substr(slash + 1);
    unsigned p = 0;
    const auto [end, err] = std::from_chars(digits.data(), digits.data() + digits.size(), p);
    if (err != std::errc{} || end != digits.data() + digits.size() || digits.empty() || p > bits)
        return std::nullopt;
    n.prefix = p;
    return n;
}

asio::ip::address unmapped(const asio::ip::address& a) {
    if (a.is_v6()) {
        const auto v6 = a.to_v6();
        if (v6.is_v4_mapped()) return asio::ip::make_address_v4(asio::ip::v4_mapped, v6);
    }
    return a;
}

std::optional<Role> admit(const std::vector<AllowEntry>& allow, const asio::ip::address& a) {
    if (allow.empty()) {
        if (a.is_loopback()) return Role::control;
        return std::nullopt;
    }
    const AllowEntry* best = nullptr;
    for (const auto& e : allow)
        if (e.network.contains(a) && (!best || e.network.prefix > best->network.prefix)) best = &e;
    if (!best) return std::nullopt;
    return best->role;
}

Settings Settings::from_json(const nlohmann::json& j) {
    if (!j.is_object()) throw std::invalid_argument("osc is not an object");
    Settings s;
    s.enabled = flag(j, "enabled");
    s.port    = number<std::uint16_t>(j, "port", 1, 65535);
    const auto& bind = member(j, "bind");
    if (!bind.is_string()) throw std::invalid_argument("osc.bind is not text");
    s.bind = bind.get<std::string>();
    s.udp  = flag(j, "udp");
    s.tcp  = flag(j, "tcp");
    const auto& allow = member(j, "allow");
    if (!allow.is_array()) throw std::invalid_argument("osc.allow is not a list");
    for (std::size_t k = 0; k < allow.size(); ++k) {
        const auto& e   = allow[k];
        const auto where = "osc.allow[" + std::to_string(k) + "]";
        if (!e.is_object() || !e.contains("cidr") || !e["cidr"].is_string() || !e.contains("role") ||
            !e["role"].is_string())
            throw std::invalid_argument(where + " is not {cidr, role}");
        AllowEntry entry;
        entry.text = e["cidr"].get<std::string>();
        const auto net = parse_network(entry.text);
        if (!net) throw std::invalid_argument(where + ".cidr is not a network");
        entry.network = *net;
        const auto role = e["role"].get<std::string>();
        if (role == "control")   entry.role = Role::control;
        else if (role == "read") entry.role = Role::read;
        else throw std::invalid_argument(where + ".role is not control or read");
        s.allow.push_back(std::move(entry));
    }
    s.lease_seconds           = number<int>(j, "leaseSeconds", 5, 600);
    s.max_clients             = number<int>(j, "maxClients", 1, 256);
    s.max_patterns_per_client = number<int>(j, "maxPatternsPerClient", 1, 4096);
    s.client_bytes_per_second = number<long long>(j, "clientBytesPerSecond", 16384, 67108864);
    const auto& dest = member(j, "destinations");
    if (!dest.is_array()) throw std::invalid_argument("osc.destinations is not a list");
    s.destinations = dest;
    return s;
}

bool Settings::same_udp(const Settings& a, const Settings& b) {
    const bool wa = a.enabled && a.udp, wb = b.enabled && b.udp;
    return wa == wb && (!wa || (a.port == b.port && a.bind == b.bind));
}

bool Settings::same_tcp(const Settings& a, const Settings& b) {
    const bool wa = a.enabled && a.tcp, wb = b.enabled && b.tcp;
    return wa == wb && (!wa || (a.port == b.port && a.bind == b.bind));
}

} // namespace liveplay::plugins::osc

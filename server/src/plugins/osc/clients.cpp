// =============================================================================
// plugins/osc/clients.cpp — see clients.hpp
// =============================================================================
#include "clients.hpp"

#include <algorithm>

namespace liveplay::plugins::osc {

std::string endpoint_text(const asio::ip::address& ip, std::uint16_t port) {
    const std::string host = ip.to_string();
    return (ip.is_v6() ? "[" + host + "]" : host) + ":" + std::to_string(port);
}

std::string Client::label() const {
    return std::string{transport == Transport::tcp ? "tcp " : "udp "} + endpoint_text(ip, port);
}

std::string Client::reply_to() const {
    return endpoint_text(ip, transport == Transport::udp && reply_port ? reply_port : port);
}

std::vector<Client> ClientTable::set_rules(std::vector<AllowEntry> allow, int max_clients,
                                           std::chrono::seconds lease) {
    allow_       = std::move(allow);
    max_clients_ = std::max(1, max_clients);
    lease_       = lease;
    std::vector<Client> gone;
    for (auto it = clients_.begin(); it != clients_.end();) {
        const auto role = admit(allow_, it->second.ip);
        if (role) {
            it->second.role = *role;
            ++it;
            continue;
        }
        if (it->second.transport == Transport::udp) udp_.erase({it->second.ip, it->second.port});
        gone.push_back(std::move(it->second));
        it = clients_.erase(it);
    }
    return gone;
}

std::optional<Role> ClientTable::admits(const asio::ip::address& ip) const { return admit(allow_, ip); }

Client* ClientTable::find_udp(const asio::ip::address& ip, std::uint16_t port) {
    const auto it = udp_.find({ip, port});
    return it == udp_.end() ? nullptr : find(it->second);
}

Client* ClientTable::find(ClientId id) {
    const auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : &it->second;
}

const Client* ClientTable::find(ClientId id) const {
    const auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : &it->second;
}

Client* ClientTable::add(Transport t, const asio::ip::address& ip, std::uint16_t port, Role role,
                         Clock::time_point now) {
    if (t == Transport::udp)
        if (Client* known = find_udp(ip, port)) return known;
    if (clients_.size() >= static_cast<std::size_t>(max_clients_)) return nullptr;
    Client c;
    c.id           = next_id_++;
    c.transport    = t;
    c.ip           = ip;
    c.port         = port;
    c.role         = role;
    c.admitted     = now;
    c.last_seen    = now;
    c.error_refill = now;
    const ClientId id = c.id;
    if (t == Transport::udp) udp_[{ip, port}] = id;
    return &clients_.emplace(id, std::move(c)).first->second;
}

void ClientTable::touch(Client& c, Clock::time_point now) {
    if (now > c.last_seen) c.last_seen = now;
}

std::optional<Client> ClientTable::remove(ClientId id) {
    const auto it = clients_.find(id);
    if (it == clients_.end()) return std::nullopt;
    if (it->second.transport == Transport::udp) udp_.erase({it->second.ip, it->second.port});
    Client c = std::move(it->second);
    clients_.erase(it);
    return c;
}

std::vector<Client> ClientTable::expire(Clock::time_point now) {
    std::vector<Client> gone;
    for (auto it = clients_.begin(); it != clients_.end();) {
        const auto left = lease_left(it->second, now);
        if (!left || *left > Clock::duration::zero()) {
            ++it;
            continue;
        }
        udp_.erase({it->second.ip, it->second.port});
        gone.push_back(std::move(it->second));
        it = clients_.erase(it);
    }
    return gone;
}

std::optional<Clock::duration> ClientTable::lease_left(const Client& c, Clock::time_point now) const {
    if (c.transport != Transport::udp) return std::nullopt;
    const auto ends = c.last_seen + lease_;
    return now >= ends ? Clock::duration::zero() : ends - now;
}

bool ClientTable::take_error(Client& c, Clock::time_point now) {
    if (now > c.error_refill) {
        const double seconds = std::chrono::duration<double>(now - c.error_refill).count();
        c.error_tokens = std::min(kErrorBurst, c.error_tokens + seconds * kErrorsPerSecond);
        c.error_refill = now;
    }
    if (c.error_tokens >= 1.0) {
        c.error_tokens -= 1.0;
        return true;
    }
    ++c.errors_suppressed;
    ++c.suppressed_unlogged;
    return false;
}

std::vector<Client> ClientTable::remove_all(Transport t) {
    std::vector<Client> gone;
    for (auto it = clients_.begin(); it != clients_.end();) {
        if (it->second.transport != t) {
            ++it;
            continue;
        }
        if (t == Transport::udp) udp_.erase({it->second.ip, it->second.port});
        gone.push_back(std::move(it->second));
        it = clients_.erase(it);
    }
    return gone;
}

} // namespace liveplay::plugins::osc

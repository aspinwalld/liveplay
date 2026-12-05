// =============================================================================
// plugins/osc/shared.cpp — see shared.hpp
// =============================================================================
#include "shared.hpp"

namespace liveplay::plugins::osc {

nlohmann::json Counters::to_json() const {
    return {
        {"packetsIn", packets_in.load()},
        {"messagesIn", messages_in.load()},
        {"packetsOut", packets_out.load()},
        {"bytesOut", bytes_out.load()},
        {"malformed", malformed.load()},
        {"refused", refused.load()},
        {"overCapacity", over_capacity.load()},
        {"sendFailures", send_failures.load()},
        {"errorsSuppressed", errors_suppressed.load()},
        {"queueDrops", lane_drops.load()},
        {"admitted", admitted.load()},
        {"expired", expired.load()},
        {"closed", closed.load()},
    };
}

nlohmann::json TransportState::to_json() const {
    return {
        {"listening", listening},
        {"address", address.empty() ? nlohmann::json(nullptr) : nlohmann::json(address)},
        {"error", error.empty() ? nlohmann::json(nullptr) : nlohmann::json(error)},
    };
}

Shared::Shared(const Settings& s, Counters& c) : settings(s), counters(c) {
    clients.set_rules(s.allow, s.max_clients, std::chrono::seconds{s.lease_seconds});
}

} // namespace liveplay::plugins::osc

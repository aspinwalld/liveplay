#pragma once
// =============================================================================
// plugins/osc/shared.hpp — the state the OSC plugin's threads share
// -----------------------------------------------------------------------------
// One lock for all of it (docs/osc/OSC_DEV_GUIDE.md §8), held only for
// in-memory work: never across an ApiClient call, a socket call or a log line
// that could wait. The counters are atomics and need no lock.
// =============================================================================
#include "clients.hpp"
#include "settings.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace liveplay::plugins::osc {

// Since the server started; they survive OSC being turned off and on.
struct Counters {
    std::atomic<std::uint64_t> packets_in{0};       // packets from admitted clients (malformed included)
    std::atomic<std::uint64_t> messages_in{0};      // messages in them, bundles unpacked
    std::atomic<std::uint64_t> packets_out{0};
    std::atomic<std::uint64_t> bytes_out{0};
    std::atomic<std::uint64_t> malformed{0};        // dropped: not OSC
    std::atomic<std::uint64_t> refused{0};          // from an address the allow-list doesn't admit
    std::atomic<std::uint64_t> over_capacity{0};    // a new client while maxClients were here
    std::atomic<std::uint64_t> send_failures{0};
    std::atomic<std::uint64_t> errors_suppressed{0};// error replies over a client's budget
    std::atomic<std::uint64_t> lane_drops{0};       // messages dropped: the client's queue was full
    std::atomic<std::uint64_t> admitted{0};
    std::atomic<std::uint64_t> expired{0};          // UDP clients whose lease ran out
    std::atomic<std::uint64_t> closed{0};           // TCP connections closed

    nlohmann::json to_json() const;
};

// One transport as the status reports it.
struct TransportState {
    bool        listening = false;
    std::string address;   // where it listens, or tried to ("127.0.0.1:4482"); "" when not wanted
    std::string error;     // why it isn't listening; "" when it is, or isn't wanted

    nlohmann::json to_json() const;
};

struct Shared {
    Shared(const Settings& s, Counters& c);

    mutable std::mutex mutex;
    Settings           settings;   // in force
    ClientTable        clients;
    TransportState     udp, tcp;
    Counters&          counters;   // the plugin's: they outlive this
};

} // namespace liveplay::plugins::osc

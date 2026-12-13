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
#include <vector>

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
    std::atomic<std::uint64_t> pushed{0};           // messages sent to subscribers and destinations
    std::atomic<std::uint64_t> push_dropped{0};     // pushes too big for one UDP packet
    std::atomic<std::uint64_t> events_dropped{0};   // notifications dropped: a sink had kMaxEvents waiting

    nlohmann::json to_json() const;
};

// One transport as the status reports it.
struct TransportState {
    bool        listening = false;
    std::string address;   // where it listens, or tried to ("127.0.0.1:4482"); "" when not wanted
    std::string error;     // why it isn't listening; "" when it is, or isn't wanted
    int         receive_buffer = 0;   // UDP: the socket's receive buffer as the system set it; 0 unknown

    nlohmann::json to_json() const;
};

// A broadcast destination as the network layer last found it.
struct DestinationState {
    std::uint64_t sink = 0;     // its sink in the subscription table
    std::string   name;
    std::string   address;      // "192.168.1.40:9000" once its host is found; "" until then
    std::string   error;        // why it can't be sent to; ""
};

struct Shared {
    Shared(const Settings& s, Counters& c);

    mutable std::mutex mutex;
    Settings           settings;   // in force
    ClientTable        clients;
    TransportState     udp, tcp;
    std::vector<DestinationState> destinations;   // the enabled ones, as the network layer has them
    Counters&          counters;   // the plugin's: they outlive this
};

} // namespace liveplay::plugins::osc

#pragma once
// =============================================================================
// plugins/osc/subs.hpp — who is sent which values, and when
// -----------------------------------------------------------------------------
// Subscriptions and broadcast destinations (docs/osc/OSC_DEV_GUIDE.md §3.7,
// D-10, D-11). A sink is somewhere values go: a client that sent
// /liveplay/subscribe (its patterns last as long as it does), or a destination
// from the settings (osc.destinations), which never expires.
//
// The watcher (watch.hpp) reads the values the sinks' patterns reach and
// offers them here; this table keeps the newest value of each address, and for
// each sink the addresses whose newest value it hasn't been sent yet. The flush
// (every kFlushEvery, net.cpp) takes what each sink is due:
//   * events first (/liveplay/notify/<op>, /liveplay/cuelist/changed,
//     /liveplay/tabs/changed): they are not values, so each one counts; at
//     most kMaxEvents wait per sink, the oldest dropped past that;
//   * then state values, then time values (elapsed, remaining…) once their
//     rate says so, then meters (WP10). A value that changed twice since the
//     last flush is sent once, as it is now, so nothing grows however fast
//     LivePlay changes;
//   * within the sink's byte budget (osc.clientBytesPerSecond): the rest waits
//     for the next flush, in order.
// A new subscription, or a new destination, is sent every value it reaches
// that is known (the snapshot), and the rest as the watcher reads them.
//
// Who a pattern reaches (D-10, D-39): any address the map has, but a meter
// (/liveplay/meter/…) only for a pattern that starts /liveplay/meter/, and a
// notification (/liveplay/notify/…) only for one that starts
// /liveplay/notify/: `//` reaches every value and the two changed messages,
// never JSON or meters.
//
// A destination at the same ip:port as a UDP client is merged into it
// (set_merges): the client's sink sends what either asked for, each value once.
//
// No sockets, no API and no clock of its own: the time is passed in. Thread-safe:
// every call takes the table's own lock, held for in-memory work only.
// =============================================================================
#include "address_map.hpp"
#include "clients.hpp"
#include "shared.hpp"

#include "liveplay/osc/codec.hpp"
#include "liveplay/osc/pattern.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace liveplay::plugins::osc {

enum class ValueClass { state, time, meter };
ValueClass value_class(const Address& a);

// A sink: a client (its ClientId, counted up from 1), or a destination.
using SinkId = std::uint64_t;
inline constexpr SinkId kFirstDestination = SinkId{1} << 62;
inline bool is_destination(SinkId s) { return s >= kFirstDestination; }

inline constexpr int         kDefaultTimeHz = 10;   // a client's time values, unless it names a rate
inline constexpr std::size_t kMaxEvents     = 256;  // notifications waiting per sink
// A bundle is kept to this many bytes (with /liveplay/bundles 1, or a
// destination's bundles): under a 1500-byte Ethernet MTU with room for the
// IP and UDP headers and a tunnel's.
inline constexpr std::size_t kBundleBytes   = 1400;
inline constexpr auto        kFlushEvery    = std::chrono::milliseconds{20};
// What a sink's budget can bank: a quarter of a second's bytes, so a snapshot
// starts at once and then goes at the budget's pace.
inline constexpr double      kBudgetBankSeconds = 0.25;

// One of osc.destinations (§7), as the plugin is handed it.
struct DestinationSpec {
    std::string              name;
    std::string              host;
    std::uint16_t            port = 0;
    bool                     enabled = true;
    std::vector<std::string> patterns;
    int                      time_hz = 4;
    int                      meter_hz = 10;
    bool                     tf = false;        // booleans: "tf" sends T/F, "int" 1/0
    bool                     bundles = false;

    bool operator==(const DestinationSpec&) const = default;
};
// The settings' list (already validated). Throws std::invalid_argument, naming
// the entry, for one it can't read.
std::vector<DestinationSpec> destinations_from(const nlohmann::json& list);

// One address as the watcher read it.
struct Reading {
    std::string                       address;
    ValueClass                        cls = ValueClass::state;
    bool                              boolean = false;   // a bool leaf: T/F to a sink that asked
    std::optional<liveplay::osc::Arg> value;             // nullopt: nothing to read there now
    bool                              unread = false;    // LivePlay didn't answer: what is known stands
};

// How a client asked to be sent things; unset, a destination merged into it
// decides, else 1/0 and no bundles.
struct SinkOptions {
    std::optional<bool> tf;
    std::optional<bool> bundles;
    bool                udp = true;   // UDP: a message over kMaxUdpReply bytes can't go
};

class Subscriptions {
public:
    // `counters` (the plugin's, which outlive this) count what is pushed and
    // dropped; null in tests.
    explicit Subscriptions(const AddressMap& map, Counters* counters = nullptr);

    // osc.maxPatternsPerClient and osc.clientBytesPerSecond.
    void set_limits(std::size_t max_patterns, long long bytes_per_second);
    // The server's meterHz: no rate goes faster (§3.7).
    void set_ceiling(int hz);
    int  ceiling() const;

    // ---- Clients ---------------------------------------------------------------------
    struct Subscribed {
        std::string error;       // "" when it worked
        int         hz = 0;      // the rate its time values go at
        bool        again = false;   // it had this pattern already: the rate is updated
        std::size_t sent = 0;    // values known now, queued as its snapshot
    };
    // `hz`: the rate for its time (and meter) values, clamped to 1..ceiling();
    // kDefaultTimeHz when not given. The snapshot is what is known now; the
    // watcher reads the rest.
    Subscribed subscribe(SinkId client, std::string_view pattern, std::optional<double> hz);
    // Whether `pattern` reaches any address a subscription can; "" when it
    // does, otherwise why not.
    std::string reachable(std::string_view pattern) const;
    // One pattern, or every one (nullopt). Returns how many went.
    std::size_t unsubscribe(SinkId client, std::optional<std::string_view> pattern);
    // Its subscriptions and whatever waited for it (disconnect, gone).
    void forget(SinkId client);
    // The clients still here; every other client's sink goes.
    void retain(const std::vector<SinkId>& clients);
    std::size_t patterns_of(SinkId sink) const;

    // ---- Destinations ---------------------------------------------------------------
    // The enabled destinations in force, in the settings' order. One whose
    // settings are unchanged keeps its sink (and what it was sent); any other
    // is new, and is sent every value it reaches.
    std::vector<std::pair<SinkId, DestinationSpec>> set_destinations(const std::vector<DestinationSpec>& list);
    // Destinations at the same ip:port as a UDP client: destination -> client.
    // A destination that leaves the map is sent everything it reaches again.
    void set_merges(const std::map<SinkId, SinkId>& merges);

    // ---- The watcher -----------------------------------------------------------------
    struct Watched {
        std::vector<liveplay::osc::Pattern> patterns;   // every sink's, each once
        std::uint64_t                       generation = 0;   // changes with the patterns
        int                                 time_hz = 0;      // the fastest time rate wanted; 0 none
    };
    Watched watched() const;
    // Whether any sink's pattern reaches `address` (a value of class `cls`).
    bool wanted(std::string_view address, ValueClass cls) const;
    // What the watcher read. `complete`: it read every address any pattern
    // reaches, so an address it didn't offer has gone from the show.
    void offer(const std::vector<Reading>& readings, bool complete);
    // A notification, or a changed message: to each sink that reaches it.
    void event(const liveplay::osc::Message& m);

    // ---- The flush -------------------------------------------------------------------
    std::vector<SinkId> sinks() const;
    // The packets due to `sink` now, in order, within its byte budget.
    std::vector<std::string> take(SinkId sink, Clock::time_point now, const SinkOptions& options);

    struct SinkStatus {
        std::size_t   patterns = 0;
        std::size_t   waiting = 0;    // values and events not sent yet
        std::uint64_t pushed = 0;     // messages sent
        SinkId        merged_into = 0;
    };
    std::optional<SinkStatus> status(SinkId sink) const;
    std::size_t known() const;        // values kept

private:
    struct Sub {
        std::string            text;
        liveplay::osc::Pattern pattern;
        int                    hz = kDefaultTimeHz;
        bool                   meters = false;   // starts /liveplay/meter/
        bool                   notify = false;   // starts /liveplay/notify/
        bool                   time = false;     // could reach a time value
    };
    struct Known {
        liveplay::osc::Arg arg;
        ValueClass         cls = ValueClass::state;
        bool               boolean = false;
        bool               present = false;
        std::uint64_t      seen = 0;   // the complete offer it was last in
    };
    struct Sink {
        std::vector<Sub>                     subs;
        bool                                 destination = false;
        DestinationSpec                      spec;
        SinkId                               merged_into = 0;   // a destination a client sends for
        std::deque<std::string>              order;             // addresses waiting, oldest first
        std::unordered_map<std::string, int> waiting;           // address -> its time rate (0: state)
        std::deque<liveplay::osc::Message>   events;
        double                               tokens = 0;
        Clock::time_point                    refilled{};
        std::map<int, Clock::time_point>     due;               // a time rate -> when it may send next
        std::uint64_t                        pushed = 0;
    };

    std::optional<Sub> make_sub(std::string_view text, int hz, std::string& why) const;
    // The rate a sink takes `address` at: 0 for a state value, the fastest
    // matching subscription's for a time one (its own, and those of the
    // destinations merged into it); -1 when nothing of it reaches it.
    int reach(const Sink& s, SinkId id, std::string_view address, ValueClass cls) const;
    // merged_, from each destination's merged_into.
    void index_merges();
    static bool reaches(const Sub& sub, std::string_view address, ValueClass cls);
    static bool event_reaches(const Sub& sub, std::string_view address);
    void queue(Sink& s, const std::string& address, int hz);
    // Every known value the sink reaches (or only those `only` reaches).
    std::size_t snapshot(Sink& s, SinkId id, const Sub* only);
    void bump_generation() { ++generation_; }
    int  clamp_hz(int hz) const;

    const AddressMap&                     map_;
    Counters*                             counters_;
    mutable std::mutex                    mutex_;
    std::map<SinkId, Sink>                sinks_;
    std::map<SinkId, std::vector<SinkId>> merged_;        // client -> the destinations it sends for
    std::unordered_map<std::string, Known> known_;
    std::vector<std::string>              known_order_;   // as the watcher reads them: playlist, wall, mixer order
    std::uint64_t                         offers_ = 0;   // complete offers made
    std::uint64_t                         generation_ = 1;
    SinkId                                next_destination_ = kFirstDestination;
    std::size_t                           max_patterns_ = 256;
    double                                bytes_per_second_ = 262144;
    int                                   ceiling_ = 30;
};

} // namespace liveplay::plugins::osc

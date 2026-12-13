#pragma once
// =============================================================================
// plugins/osc/watch.hpp — reading what subscribers are sent
// -----------------------------------------------------------------------------
// A leaf's value is what REST reports at that moment (D-38), so a value that
// changes is found by reading it again. This thread does it for every address
// some subscription or destination reaches (subs.hpp), and offers what it read;
// the table sends each sink what changed (docs/osc/OSC_DEV_GUIDE.md §3.7).
//
// When it reads:
//   * kDebounce after a frame says something changed (state.hpp), or after a
//     kick (a new subscription or destination, an OSC client's write): every
//     watched address, the routes the frame may have changed read again and
//     the rest taken from what the last pass read;
//   * while a cue is on air (or the sequencer waits between cues), the time
//     values (elapsed, remaining, progress, their text, advance/due) at the
//     fastest rate a subscription asked for, never above the server's meterHz:
//     the state summary read once a tick (D-39);
//   * every kBackstop in any case, re-reading what is older than its age
//     (kSummaryAge for the summary and a load's progress, which change with no
//     frame; kRouteAge for the rest): a change no frame announces is late by
//     at most that.
// A route read is kept between passes until a frame names it, or it is too
// old. The show's document is the state model's.
//
// With LivePlay's login on, a client whose API token stops being valid loses
// its subscriptions (checked once a second), as a WebSocket is closed.
//
// Never on the I/O thread; never holds the table's or the clients' lock
// across a call to the API.
// =============================================================================
#include "address_map.hpp"
#include "handlers.hpp"
#include "shared.hpp"
#include "state.hpp"
#include "subs.hpp"

#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace liveplay::plugins::osc {

class Watch {
public:
    static constexpr auto kDebounce   = std::chrono::milliseconds{5};
    static constexpr auto kBackstop   = std::chrono::seconds{1};
    static constexpr auto kSummaryAge = std::chrono::seconds{1};
    static constexpr auto kRouteAge   = std::chrono::seconds{5};

    // `state` null (tests): the document is read through the API each pass.
    Watch(ApiClient& api, State* state, Subscriptions& subs, Shared& shared);
    ~Watch();   // stop()

    Watch(const Watch&)            = delete;
    Watch& operator=(const Watch&) = delete;

    void start();
    void stop();

    // A frame changed something: `what` is its doc_patch op, or "cue_state",
    // "playback_snapshot", "overflow". Only queues.
    void changed(std::string_view what);
    // Read soon: a subscription or a destination was added, or a client wrote.
    void kick();

    // One pass on the caller's thread (tests): every watched value, or only
    // the time values. Returns the readings it offered.
    std::size_t pass_now(bool time_only = false);

    struct Stats {
        std::uint64_t passes = 0;        // every watched value read
        std::uint64_t time_passes = 0;   // the time values only
        double        last_ms = 0;       // the last pass of every value, in milliseconds
        std::size_t   watched = 0;       // the addresses it read
    };
    Stats stats() const;

private:
    struct Cached {
        std::shared_ptr<const nlohmann::json> body;
        Clock::time_point                     at{};
    };

    void run();
    std::size_t pass(bool time_only, const std::set<std::string>& stale, bool all_stale);
    void check_tokens(Clock::time_point now);

    ApiClient&          api_;
    State*              state_;
    Subscriptions&      subs_;
    Shared&             shared_;
    const AddressMap&   map_;
    const HandlerTable  handlers_;

    // The thread's own; pass() runs on it (or a test's thread, without it).
    std::map<std::string, Cached>  cache_;
    std::uint64_t                  generation_ = 0;     // the patterns' templates_ was made for
    std::vector<const Address*>    templates_;          // the map's leaves some pattern may reach
    int                            time_hz_ = 0;
    bool                           on_air_ = false;
    Clock::time_point              tokens_checked_{};

    mutable std::mutex      mutex_;
    std::condition_variable cv_;
    bool                    stopping_ = false;
    bool                    pending_ = false;
    Clock::time_point       pending_since_{};
    std::set<std::string>   stale_;          // routes the frames since the last pass changed
    bool                    all_stale_ = false;
    Stats                   stats_;
    std::thread             thread_;
};

// The routes a change makes stale (a frame's op or type): paths, or a path
// prefix ending in '/'. `all` when it may have changed anything; nothing, and
// `pass` false, when it changes no value.
struct Staleness {
    std::vector<std::string_view> routes;
    bool all = false;
    bool pass = true;
};
Staleness stale_after(std::string_view what);

} // namespace liveplay::plugins::osc

#pragma once
// =============================================================================
// plugins/osc/state.hpp — what the OSC interface keeps of LivePlay between messages
// -----------------------------------------------------------------------------
// The plugin learns of changes the way every client does: from the frames of
// its virtual session (ApiClient::on_frame; docs/osc/OSC_DEV_GUIDE.md §3.6).
// The callback runs under the control server's ws_mutex, so it only queues
// the frame; a thread of its own, or a message about to read, takes the
// queue and applies it. The queue is bounded: a meters frame replaces the one
// before it, and past kMaxQueued other frames everything is re-read rather
// than any change lost.
//
// What it keeps:
//   * the show's document as REST serves it (GET /api/project/header and
//     the paged GET /api/project/items, cart-only items included): the
//     costly read, which a cue number needs on every message. It is read
//     again once a frame says it changed (kDocumentOps), and in any case
//     once it is kMaxAge old: a save that carries the desktop's document
//     replaces the server's without a frame;
//   * the sequencer's wait between cues (advance_pending), which no route
//     reports;
//   * /liveplay/notify/<op> for each doc_patch, /liveplay/cuelist/changed and
//     /liveplay/tabs/changed, handed to a sink (the subscriptions, subs.hpp);
//   * and it tells the watcher (watch.hpp) what each frame changed, so
//     subscribers are sent the values that moved.
// Everything else a leaf reads (the summary, the buses, the master) is read
// through the API by the message that needs it, so a read answers what REST
// answers at that moment (space.hpp).
//
// Locks: the queue's lock is the only one the callback takes. The model's
// is held for in-memory work only, never across an API call; reading the
// document again takes a third lock, so two lanes don't fetch it twice at once.
// =============================================================================
#include "liveplay/osc/codec.hpp"
#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace liveplay::plugins::osc {

using StateClock = std::chrono::steady_clock;

// One item of the show, as the leaves read it.
struct CueInfo {
    std::string         uuid;
    std::vector<int>    index;        // zero-based playlist path; empty for a cart-only item
    std::string         type;
    std::string         name;         // displayName
    std::string         color;
    double              volume = 1.0; // linear; 1 (unity) when the item doesn't say
    double              duration = 0; // the file's length, when known
    double              in_point = 0;
    double              out_point = 0;
    bool                cart_only = false;
};

// The show's document: the header, and every item in playlist order.
struct Document {
    nlohmann::json         header;      // GET /api/project/header
    std::vector<CueInfo>   cues;        // the playlist, in order, groups and their children
    std::vector<CueInfo>   cart_only;   // header.cartOnlyItems
    int                    display_start = 0;

    // Any item by uuid, playlist first; nullptr when the show hasn't it.
    const CueInfo* find(std::string_view uuid) const;

    // Builds the uuid index; whoever fills the lists calls it once after.
    void index_uuids();

private:
    std::unordered_map<std::string, std::pair<bool, std::size_t>> by_uuid_;   // cart_only, position
};

// The show's indexDisplayStart, as the desktop reads it (utils/indexDisplay.ts):
// a whole number, at least 0; 0 when absent.
int display_start_of(const nlohmann::json& header);

// Reads the document through the API: the header, then the playlist 1000
// top-level items a request. nullptr, with `why`, when a read failed.
std::shared_ptr<const Document> read_document(ApiClient& api, std::string& why);

// The sequencer's wait between cues, as the last advance_pending said.
struct Advance {
    bool                  pending = false;
    std::string           from_uuid;
    StateClock::time_point due{};
};

class State {
public:
    static constexpr std::size_t kMaxQueued = 4096;
    static constexpr auto        kMaxAge    = std::chrono::seconds{5};

    // Handed each message LivePlay pushes: /liveplay/notify/<op>, and the
    // changed messages. Called with the model's lock held, in frame order:
    // it must only queue.
    using Sink = std::function<void(const liveplay::osc::Message&)>;

    // Registers the virtual session. `subscribe` false (tests): no frames.
    // `max_age`: how long the document is kept without a frame (tests).
    explicit State(ApiClient& api, bool subscribe = true, StateClock::duration max_age = kMaxAge);
    ~State();   // stop(), then the session goes

    State(const State&)            = delete;
    State& operator=(const State&) = delete;

    // The thread that applies frames as they come. Without it, a read
    // applies them first.
    void start();
    void stop();

    void set_sink(Sink sink);

    // Told what changed, once it is applied: a doc_patch's op, or
    // "cue_state", "playback_snapshot", "overflow". Called with the model's
    // lock held, in frame order: it must only queue (the watcher, watch.hpp).
    using Changed = std::function<void(std::string_view what)>;
    void set_on_change(Changed changed);

    // The show's document, read again when a frame or its age says so.
    std::shared_ptr<const Document> document(std::string& why);
    Advance advance();

    // A frame as the virtual session delivers it (tests call it directly).
    void deliver(std::string frame);

    // Applies what is queued. Every read starts with it, so a change whose
    // frame came before the message is never missed.
    void sync();

    struct Stats {
        std::uint64_t frames = 0;        // applied
        std::uint64_t malformed = 0;
        std::uint64_t overflows = 0;     // times the queue overflowed (everything re-read)
        std::uint64_t document_reads = 0;
        std::uint64_t notified = 0;      // messages handed to the sink
    };
    Stats stats() const;

private:
    struct Queued {
        StateClock::time_point at;
        std::string            frame;
    };
    void apply_locked(const Queued& q);
    void doc_patch_locked(const nlohmann::json& f, StateClock::time_point at);
    void invalidate_locked();
    void notify_locked(const liveplay::osc::Message& m);
    void changed_locked(std::string_view what);
    void run();

    ApiClient&                 api_;
    const StateClock::duration max_age_;

    mutable std::mutex      queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<Queued>      queue_;
    std::optional<Queued>   meters_;          // the newest meters frame only
    bool                    overflowed_ = false;
    bool                    stopping_ = false;

    mutable std::mutex              mutex_;
    std::shared_ptr<const Document> document_;
    StateClock::time_point          document_at_{};
    std::uint64_t                   generation_ = 0;   // bumped by every change to the document
    std::uint64_t                   document_generation_ = 0;
    Advance                         advance_;
    Sink                            sink_;
    Changed                         changed_;
    Stats                           stats_;

    std::mutex   fetch_mutex_;   // one document read at a time
    std::thread  thread_;
    liveplay::plugins::FrameSubscription subscription_{nullptr, [](void*) {}};
};

// What a doc_patch op does to the document: true when it may have changed
// the header or the items.
bool changes_document(std::string_view op);
// The doc_patch ops that are about one connection, not the show: never
// forwarded (§3.6).
bool connection_scoped(std::string_view op);

} // namespace liveplay::plugins::osc

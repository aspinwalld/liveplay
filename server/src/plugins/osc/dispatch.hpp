#pragma once
// =============================================================================
// plugins/osc/dispatch.hpp — what the OSC interface does with a message
// -----------------------------------------------------------------------------
// Each message runs on its client's lane (lanes.hpp), off the I/O thread, so
// it may call the API and wait for it. Here it is
//   * found in the address map (osc.json, address_map.hpp): a literal address
//     names one entry; a pattern (§3.3) is matched against the concrete
//     addresses the show has right now (space.hpp), and may reach the targets
//     of one kind of command (every cue's stop, every bus's mute), never a
//     mix of commands, or commands and reads; or the leaves it matches, to
//     read every one, or one kind of leaf to write (every bus's mute). Meters
//     only by a pattern that starts /liveplay/meter/ (§3.7), and never the
//     session, the tunnel, the queries or what only LivePlay sends: those are
//     named. A pattern reads at most kMaxPatternValues values over UDP and
//     kMaxPatternValuesTcp over TCP;
//   * given its arguments by the address's kind (args.hpp): a trigger's
//     release is ignored, as a button's would be (D-22);
//   * held to who may do what (docs/osc/OSC_DEV_GUIDE.md §3.9): with the
//     login off, an admitted client acts as an operator would; with it on, it
//     must first send /liveplay/connect with an API token (D-28), which is
//     checked again on every message that needs it, so a revoked token stops
//     working at once; a client the allow-list admits as "read" may read and
//     keep its session (ping, connect, replyPort), nothing else;
//   * refused when a single-target verb (play, arm, seek…) would reach more
//     than one target (D-12);
//   * handed to its handler (handlers.hpp), once per target, in playlist,
//     cart-wall or mixer order;
//   * answered (§3.4): an error or a refusal on /liveplay/reply/<address>,
//     within the client's error budget; "ok" only after /liveplay/alwaysReply 1.
// The session's addresses, and /liveplay/version, are answered here: the
// subscriptions among them (subs.hpp), whose values the watcher reads
// (watch.hpp). A write, or a command, asks the watcher to read again at once,
// so subscribers are sent what it changed.
// =============================================================================
#include "address_map.hpp"
#include "handlers.hpp"
#include "lanes.hpp"
#include "shared.hpp"
#include "subs.hpp"

#include "liveplay/osc/codec.hpp"
#include "liveplay/osc/pattern.hpp"
#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liveplay::plugins::osc {

inline constexpr std::size_t kMaxPatternValues    = 256;
inline constexpr std::size_t kMaxPatternValuesTcp = 4096;

class Dispatcher {
public:
    // Hands one OSC packet to the network layer for a client (Net::send).
    using Send = std::function<void(ClientId, std::string packet)>;

    // `state` is the state model the show is read from; null (tests), each
    // message reads it through the API. `subs` holds the subscriptions, and
    // `kick` asks the watcher to read again; null and empty (tests), the
    // subscription addresses answer that they can't be had here.
    Dispatcher(ApiClient& api, Shared& shared, Send send, State* state = nullptr, Subscriptions* subs = nullptr,
               std::function<void()> kick = {});
    ~Dispatcher();   // stop()

    Dispatcher(const Dispatcher&)            = delete;
    Dispatcher& operator=(const Dispatcher&) = delete;

    // From the I/O thread: queues the message on its client's lane. Never
    // blocks; a full lane drops it (counted).
    void post(ClientId id, liveplay::osc::Message m);

    // Drops what is queued and joins the lanes' threads; a message being
    // handled finishes first (at most an API call's timeout). Idempotent.
    void stop();

    // The handlers osc.json names that the dispatcher answers itself.
    static const std::vector<std::string_view>& own_handlers();
    // "" when the embedded osc.json and this build agree on the handlers;
    // otherwise what differs. The plugin won't start without agreement. Throws
    // when the embedded map doesn't parse.
    static std::string check_handlers();

private:
    // One handler call: an address of the map, and a target of it.
    struct Job {
        const Address* address = nullptr;
        Target         target;
    };

    std::optional<Who> who(ClientId id) const;

    // Each returns what happened, for the debug log.
    void        handle(ClientId id, const liveplay::osc::Message& m);
    std::string literal(const Who& w, const liveplay::osc::Message& m);
    std::string pattern(const Who& w, const liveplay::osc::Message& m);
    // A pattern's leaves: every one it matches read, or the one kind of leaf
    // it matches written.
    std::string leaves(const Who& w, const liveplay::osc::Message& m, const liveplay::osc::Pattern& pat,
                       const std::vector<const Address*>& reads);
    // A trigger's or value address's arguments; nullopt, with the error
    // already sent, when they're wrong. A trigger's release comes back with
    // fire == false.
    std::optional<Parsed> arguments(const Who& w, const liveplay::osc::Message& m, const Address& a,
                                    std::string& outcome);
    // The role and the login, for anything but the session: nullopt when the
    // client may go on, else what was answered.
    std::optional<std::string> may_not(const Who& w, const liveplay::osc::Message& m, bool writes);
    // Runs each job's handler, in order, and answers.
    std::string run(const Who& w, const liveplay::osc::Message& m, const std::vector<Job>& jobs, const Parsed& args,
                    Show& show);
    std::string run(const Who& w, const liveplay::osc::Message& m, const Address& a, const Parsed& args,
                    const std::vector<Target>& targets, Show& show);

    std::string session(const Who& w, const liveplay::osc::Message& m, const Address& a);
    std::string ping(const Who& w, const liveplay::osc::Message& m);
    std::string version(const Who& w, const liveplay::osc::Message& m);
    // The server's version (and its meterHz, the ceiling on subscription
    // rates), read once; nullopt, with why, when it can't be.
    std::optional<std::string> version_text(std::string& why);
    std::string connect(const Who& w, const liveplay::osc::Message& m);
    std::string disconnect(const Who& w);
    std::string reply_port(const Who& w, const liveplay::osc::Message& m);
    std::string always_reply(const Who& w, const liveplay::osc::Message& m);
    std::string subscribe(const Who& w, const liveplay::osc::Message& m);
    std::string unsubscribe(const Who& w, const liveplay::osc::Message& m);
    std::string bundles(const Who& w, const liveplay::osc::Message& m);
    std::string booleans(const Who& w, const liveplay::osc::Message& m);

    // nullopt when the login lets this client act; otherwise why not. With
    // the login on, its token is checked with the server each time.
    std::optional<std::string> login_refuses(const Who& w);

    // A packet back to the client. One too big for UDP becomes an error that
    // says to use TCP. Returns what was sent, for the log.
    std::string reply(const Who& w, std::string_view sent, const liveplay::osc::Message& m);
    // /liveplay/reply/<address> with status "error" or "denied", within the
    // client's error budget (20 a second): past it, counted and not sent.
    std::string refuse(const Who& w, std::string_view sent, std::string_view status, std::string message,
                       int http = 0);

    ApiClient&          api_;
    Shared&             shared_;
    Send                send_;
    State*              state_;
    Subscriptions*      subs_;
    std::function<void()> kick_;
    const AddressMap&   map_;
    const HandlerTable  handlers_;
    std::mutex          version_mutex_;
    std::string         version_;   // the server's, read once
    LanePool            lanes_;     // last: joined before what its jobs use goes
};

} // namespace liveplay::plugins::osc

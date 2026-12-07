// =============================================================================
// plugins/osc/handlers_later.cpp — the addresses later work answers, and the
// ones only LivePlay sends
// -----------------------------------------------------------------------------
// Each name the map uses is registered, so the start-up check holds the map
// and the build together from the first address on (handlers.hpp). Until
// subscriptions (WP8) and meters (WP10) are built, these answer an error that
// says so; each work package replaces its own entries here with the real
// handlers.
// =============================================================================
#include "handlers.hpp"

#include <format>

namespace liveplay::plugins::osc {

namespace {

Handler not_yet(std::string what) {
    return [what = std::move(what)](const Call&) { return Outcome::error(what); };
}

} // namespace

void add_later_handlers(HandlerTable& t) {
    const std::string meter = "LivePlay's OSC interface doesn't send meters yet (WP10)";
    for (const char* name : {"meter.bus", "meter.cue", "meter.lane", "meter.master"}) t[name] = not_yet(meter);

    const std::string subs = "LivePlay's OSC interface doesn't take subscriptions yet (WP8)";
    for (const char* name : {"session.subscribe", "session.unsubscribe", "session.bundles"}) t[name] = not_yet(subs);

    // What LivePlay sends: a client sending it back is told so.
    for (const char* name : {"out.cuelist_changed", "out.notify", "out.pong", "out.tabs_changed"})
        t[name] = [](const Call& c) {
            return Outcome::error(std::format("LivePlay sends {}; it doesn't take it", c.address.address));
        };
    // Except a reply, which is dropped: answering one could start two LivePlay
    // servers (or a client that answers errors) refusing each other forever.
    t["out.reply"] = [](const Call&) {
        Outcome o;
        o.quiet = true;
        return o;
    };
}

} // namespace liveplay::plugins::osc

// =============================================================================
// plugins/osc/handlers_later.cpp — the addresses later work answers, and the
// ones only LivePlay sends
// -----------------------------------------------------------------------------
// Each name the map uses is registered, so the start-up check holds the map
// and the build together from the first address on (handlers.hpp). Until the
// state model (WP7) reads leaves and answers queries, subscriptions (WP8)
// and meters (WP10) are built, these answer an error that says so; each work
// package replaces its own entries here with the real handlers.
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
    const std::string leaf = "LivePlay's OSC interface doesn't read or write this yet: leaves come with its "
                             "state model (WP7)";
    for (const char* name :
         {"advance.read", "bus.dsp", "bus.fader", "bus.field", "bus.gain", "bus.mute", "bus.pan", "bus.pfl",
          "bus.send_fader", "bus.send_level", "bus.send_tap", "cue.field", "cue.state", "cue.time", "cue.volume",
          "master.fader", "master.gain", "master.limiter", "master.trim", "next.read", "preview.mono",
          "preview.read", "project.progress", "project.read", "project.setting", "selection.read", "ui.locale",
          "ui.showmode"})
        t[name] = not_yet(leaf);

    const std::string meter = "LivePlay's OSC interface doesn't send meters yet (WP10)";
    for (const char* name : {"meter.bus", "meter.cue", "meter.lane", "meter.master"}) t[name] = not_yet(meter);

    const std::string query = "LivePlay's OSC interface doesn't answer this query yet: queries come with its "
                              "state model (WP7)";
    for (const char* name : {"query.buses", "query.cart_pages", "query.cuelist", "query.engine_stats",
                             "query.health", "query.state", "query.tabs", "query.whoami"})
        t[name] = not_yet(query);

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

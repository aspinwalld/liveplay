// =============================================================================
// plugins/osc/handlers_master.cpp — the master and Preview commands
// -----------------------------------------------------------------------------
// The master's gain nudges, limiter and ceiling; Preview's stop and mono
// check. The master's gain and fader as values are leaves (WP7, WP9).
// =============================================================================
#include "handlers.hpp"

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

Outcome post(const Call& c, std::string_view path, const json& body) {
    return from_api(c.api.request("POST", path, &body));
}

} // namespace

void add_master_handlers(HandlerTable& t) {
    // /liveplay/master/gain/+ 1.5 and /liveplay/master/gain/- 1.5: the API's
    // delta, which it adds to the gain it has (no read, no race).
    t["master.gain_delta"] = [](const Call& c) {
        const double delta = c.address.verb() == "-" ? -c.args.number : c.args.number;
        return post(c, "/api/master/gain", json{{"delta", delta}});
    };
    // No "enabled": the route toggles.
    t["master.limiter_toggle"] = [](const Call& c) { return post(c, "/api/master/limiter", json::object()); };
    t["master.ceiling"]        = [](const Call& c) { return post(c, "/api/master/ceiling", json{{"db", c.args.number}}); };

    t["preview.stop"] = [](const Call& c) { return from_api(c.api.request("DELETE", "/api/preview")); };

    // The mono route takes the state to set, so the toggle reads it first:
    // the Preview bus's monoCheck in the state summary.
    t["preview.mono_toggle"] = [](const Call& c) {
        std::string why;
        const auto* buses = c.show.buses(why);
        if (!buses) return Outcome::error(why);
        for (const auto& b : *buses)
            if (b.preview) return post(c, "/api/preview/mono", json{{"mono", !b.mono_check}});
        return Outcome::error("no bus holds the preview role");
    };
}

} // namespace liveplay::plugins::osc

// =============================================================================
// plugins/osc/handlers_transport.cpp — GO, the stops, panic, pause, the
// selection, Up Next and Show Mode
// -----------------------------------------------------------------------------
// Each is the REST route (or WebSocket command) its osc.json entry covers,
// sent as the client. None names a target.
// =============================================================================
#include "handlers.hpp"

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

Outcome post(const Call& c, std::string_view path, const json& body,
             std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    return from_api(c.api.request("POST", path, &body, timeout));
}

// A stop with the message's fade, or a cut.
Handler stop(const char* path, bool cut) {
    return [path, cut](const Call& c) {
        std::string why;
        const auto body = fade_body(c.args, cut, why);
        if (!body) return Outcome::error(why);
        return post(c, path, *body);
    };
}

// Moves the selection `delta` items, in this tab or (scope "show") across tabs.
Outcome step(const Call& c, long long delta) {
    json body{{"delta", delta}};
    if (const Param* scope = c.args.param("scope")) body["scope"] = scope->text;
    return post(c, "/api/selection", body);
}

} // namespace

void add_transport_handlers(HandlerTable& t) {
    // Plays what is up next: it may wait for a cue still decoding.
    t["transport.go"] = [](const Call& c) { return post(c, "/api/transport/go", json::object(), kSlowCall); };

    t["transport.stop_all"]         = stop("/api/transport/stop_all", false);
    t["transport.stop_all_cut"]     = stop("/api/transport/stop_all", true);
    t["transport.stop_current"]     = stop("/api/transport/stop_current", false);
    t["transport.stop_current_cut"] = stop("/api/transport/stop_current", true);

    t["transport.panic"]        = [](const Call& c) { return post(c, "/api/transport/panic", json::object()); };
    t["transport.pause_toggle"] = [](const Call& c) { return post(c, "/api/transport/pause_toggle", json::object()); };

    t["select.next"]     = [](const Call& c) { return step(c, 1); };
    t["select.previous"] = [](const Call& c) { return step(c, -1); };
    // The value is a whole number (the map's "i"): parse_value made sure.
    t["select.step"] = [](const Call& c) { return step(c, static_cast<long long>(c.args.number)); };

    t["selection.clear"] = [](const Call& c) { return post(c, "/api/selection", json{{"itemUuid", ""}}); };
    // Up Next's override cleared: the playlist's own next cue is up again.
    t["next.clear"] = [](const Call& c) {
        return from_api(c.api.command(json{{"type", "set_next_item"}, {"item_uuid", ""}}));
    };

    // No "enabled": the route toggles.
    t["ui.showmode_toggle"] = [](const Call& c) { return post(c, "/api/ui/showmode", json::object()); };
}

} // namespace liveplay::plugins::osc

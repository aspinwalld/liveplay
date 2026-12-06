// =============================================================================
// plugins/osc/handlers_cue.cpp — /liveplay/cue/<cue>/… and /liveplay/cue_id/<uuid>/…
// -----------------------------------------------------------------------------
// The cue verbs. Carts take the same ones (pause, resume, preview, seek, gain)
// for the cue they play (§3.1); cue_of() finds it whichever way the address
// named it.
// =============================================================================
#include "handlers.hpp"

#include <algorithm>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

Outcome post(const Call& c, std::string_view path, const json& body,
             std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    return from_api(c.api.request("POST", path, &body, timeout));
}

// The address spelled a uuid itself (/liveplay/cue_id/<uuid>/…), so nothing
// has checked that the show has it.
bool spelled_uuid(const Call& c) { return c.target.item_uuid.empty() && !c.target.value("<uuid>").empty(); }

// The target's cue, as a request path can carry it.
std::optional<std::string> cue_for_path(const Call& c, std::string& why) {
    auto uuid = cue_of(c, why);
    if (uuid && !path_safe(*uuid)) {
        why = std::format("cue {} has a character LivePlay can't send in a request path", *uuid);
        return std::nullopt;
    }
    return uuid;
}

// The target's cue, known to be in the show: for the routes that would take
// any uuid and set state from it (selection, Up Next).
std::optional<std::string> known_cue(const Call& c, std::string& why) {
    auto uuid = cue_of(c, why);
    if (!uuid || !spelled_uuid(c)) return uuid;
    const auto* list = c.show.cues(why);
    if (!list) return std::nullopt;
    if (std::none_of(list->begin(), list->end(), [&](const CueInfo& ci) { return ci.uuid == *uuid; })) {
        why = std::format("there is no cue {}", *uuid);
        return std::nullopt;
    }
    return uuid;
}

// POST /api/project/items/<uuid>/<verb>.
Outcome item(const Call& c, std::string_view verb, const json& body,
             std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    std::string why;
    const auto uuid = cue_for_path(c, why);
    if (!uuid) return Outcome::error(why);
    return post(c, std::format("/api/project/items/{}/{}", *uuid, verb), body, timeout);
}

// A literal /liveplay/cue/<word>/… (not one a pattern found).
bool spelled(const Call& c, std::string_view word) {
    return c.target.item_uuid.empty() && c.target.value("<cue>") == word;
}

Outcome stop(const Call& c, bool cut) {
    std::string why;
    const auto body = fade_body(c.args, cut, why);
    if (!body) return Outcome::error(why);
    return item(c, "stop", *body);
}

} // namespace

void add_cue_handlers(HandlerTable& t) {
    // A play may wait for a cue still decoding (ProjectState::play_item).
    t["cue.play"] = [](const Call& c) {
        if (spelled(c, "selected")) return post(c, "/api/transport/play_selected", json::object(), kSlowCall);
        const std::string number = c.target.item_uuid.empty() ? c.target.value("<cue>") : std::string{};
        if (!number.empty() && number != "next" && number != "current") {
            // A cue number goes to the API as its index path: no playlist read.
            std::string why;
            const auto index = c.show.cue_index(number, why);
            if (!index) return Outcome::error(why);
            return post(c, "/api/transport/play_index", json{{"index", *index}}, kSlowCall);
        }
        return item(c, "play", json::object(), kSlowCall);
    };

    t["cue.stop"]     = [](const Call& c) { return stop(c, false); };
    t["cue.stop_cut"] = [](const Call& c) { return stop(c, true); };
    t["cue.pause"]    = [](const Call& c) { return item(c, "pause", json::object()); };
    t["cue.resume"]   = [](const Call& c) { return item(c, "resume", json::object()); };

    // Up Next. The selected cue has its own route; any other is the
    // WebSocket's set_next_item, as the desktop sends it.
    t["cue.arm"] = [](const Call& c) {
        if (spelled(c, "selected")) return post(c, "/api/transport/arm_selected", json::object());
        std::string why;
        const auto uuid = known_cue(c, why);
        if (!uuid) return Outcome::error(why);
        return from_api(c.api.command(json{{"type", "set_next_item"}, {"item_uuid", *uuid}}));
    };

    t["cue.select"] = [](const Call& c) {
        std::string why;
        const auto uuid = known_cue(c, why);
        if (!uuid) return Outcome::error(why);
        return post(c, "/api/selection", json{{"itemUuid", *uuid}});
    };

    // Auditions it on the Preview bus; `from <seconds>` starts there (a second
    // of the source file) instead of at its in-point.
    t["cue.preview"] = [](const Call& c) {
        std::string why;
        const auto uuid = cue_of(c, why);
        if (!uuid) return Outcome::error(why);
        json body{{"itemUuid", *uuid}};
        if (const Param* from = c.args.param("from")) body["startSeconds"] = from->number;
        return post(c, "/api/preview", body, kSlowCall);
    };

    t["cue.seek"] = [](const Call& c) { return item(c, "seek", json{{"seconds", c.args.number}}); };

    // The cue's live gain, as the desktop's fader sends it.
    t["cue.gain"] = [](const Call& c) {
        std::string why;
        const auto uuid = cue_of(c, why);
        if (!uuid) return Outcome::error(why);
        return from_api(c.api.command(json{{"type", "gain"}, {"item_uuid", *uuid}, {"db", c.args.number}}));
    };
}

} // namespace liveplay::plugins::osc

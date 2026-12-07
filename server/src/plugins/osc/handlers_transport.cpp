// =============================================================================
// plugins/osc/handlers_transport.cpp — GO, the stops, panic, pause, the
// selection, Up Next and Show Mode
// -----------------------------------------------------------------------------
// Each is the REST route (or WebSocket command) its osc.json entry covers,
// sent as the client. None names a target.
//
// Their leaves: Show Mode and the default locale as their routes report them;
// the selection (GET /api/selection) and Up Next (the summary's, override or
// derived) with the cue's on-screen number and name, "" when there is none;
// and the sequencer's wait between cues, which only its advance_pending
// frames tell (state.hpp): not pending until the first one after OSC starts.
// =============================================================================
#include "handlers.hpp"

#include <algorithm>
#include <chrono>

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

// The on-screen number of a cue the show has; "" for a cart-only one or none.
std::optional<std::string> number_of_uuid(const Call& c, const std::string& uuid, std::string& why) {
    if (uuid.empty()) return std::string{};
    const Document* doc = c.show.document(why);
    if (!doc) return std::nullopt;
    const CueInfo* cue = doc->find(uuid);
    if (!cue || cue->index.empty()) return std::string{};
    return c.show.number_of(cue->index, why);
}

std::string last_part(const Address& a) { return a.parts.empty() ? std::string{} : a.parts.back().text; }

Value read_showmode(const Call& c) {
    std::string why;
    const json* r = c.show.get("/api/ui/showmode", "Show Mode", why);
    if (!r) return Value::fail(why);
    return bool_value(r->value("enabled", false));
}

Value read_locale(const Call& c) {
    std::string why;
    const json* r = c.show.get("/api/ui/locale", "the locale", why);
    if (!r) return Value::fail(why);
    return text_value(text_of(*r, "locale"));
}

Value read_selection(const Call& c) {
    std::string why;
    const json* r = c.show.get("/api/selection", "the selection", why);
    if (!r) return Value::fail(why);
    const std::string uuid = text_of(*r, "itemUuid");
    const std::string leaf = last_part(c.address);
    if (leaf == "id") return text_value(uuid);
    if (leaf == "number") {
        const auto n = number_of_uuid(c, uuid, why);
        return n ? text_value(*n) : Value::fail(why);
    }
    if (uuid.empty()) return text_value("");
    const Document* doc = c.show.document(why);
    if (!doc) return Value::fail(why);
    const CueInfo* cue = doc->find(uuid);
    return text_value(cue ? cue->name : std::string{});
}

Value read_next(const Call& c) {
    std::string why;
    const json* s = c.show.summary(why);
    if (!s) return Value::fail(why);
    const auto it = s->find("next");
    const json next = it != s->end() && it->is_object() ? *it : json::object();
    const std::string leaf = last_part(c.address);
    if (leaf == "id") return text_value(text_of(next, "itemUuid"));
    if (leaf == "name") return text_value(text_of(next, "name"));
    if (leaf == "source") return text_value(text_of(next, "source"));
    // The summary's own index path, numbered as the operator reads it.
    std::vector<int> index;
    if (const auto i = next.find("index"); i != next.end() && i->is_array())
        for (const auto& k : *i)
            if (k.is_number_integer()) index.push_back(k.get<int>());
    if (index.empty()) return text_value("");
    const auto n = c.show.number_of(index, why);
    return n ? text_value(*n) : Value::fail(why);
}

Value read_advance(const Call& c) {
    const Advance a = c.show.advance().value_or(Advance{});
    const std::string leaf = last_part(c.address);
    if (leaf == "pending") return bool_value(a.pending);
    if (leaf == "due") {
        if (!a.pending) return real_value(0);
        const auto left = std::chrono::duration<double>(a.due - StateClock::now()).count();
        return real_value(std::max(0.0, left));
    }
    std::string why;
    const auto n = number_of_uuid(c, a.pending ? a.from_uuid : std::string{}, why);
    return n ? text_value(*n) : Value::fail(why);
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

    t["ui.showmode"] = leaf(read_showmode, [](const Call& c, const json& v) {
        return post(c, "/api/ui/showmode", json{{"enabled", v}});
    });
    // The installation's default, which the sessions without a choice of
    // their own follow.
    t["ui.locale"] = leaf(read_locale, [](const Call& c, const json& v) {
        return post(c, "/api/ui/locale", json{{"locale", v}});
    });
    t["selection.read"] = leaf(read_selection);
    t["next.read"]      = leaf(read_next);
    t["advance.read"]   = leaf(read_advance);
}

} // namespace liveplay::plugins::osc

// =============================================================================
// plugins/osc/handlers_cue.cpp — /liveplay/cue/<cue>/… and /liveplay/cue_id/<uuid>/…
// -----------------------------------------------------------------------------
// The cue verbs. Carts take the same ones (pause, resume, preview, seek, gain)
// for the cue they play (§3.1); cue_of() finds it whichever way the address
// named it.
//
// The cue leaves, and the cart leaves that share them. A cue reads what REST
// says of it: its name, colour and saved volume from the playlist (GET
// /api/project/items), its transport and times from the state summary's
// playing[] (a stopped cue has played none of its trimmed length), armed
// from the summary's Up Next, selected from GET /api/selection. A cart reads
// the summary's cart wall: an empty one reads "" and stopped, and has no
// volume, length or time; one that plays a whole playlist tab reads the tab's
// name and colour, type "tab", and plays while any of the tab's cues does.
// =============================================================================
#include "handlers.hpp"

#include "values.hpp"

#include <algorithm>
#include <cmath>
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

// PATCH /api/project/items/<uuid>: the cue a target names, or the one a cart plays.
Outcome item_patch(const Call& c, const json& body) {
    std::string why;
    const auto uuid = cue_for_path(c, why);
    if (!uuid) return Outcome::error(why);
    return from_api(c.api.request("PATCH", std::format("/api/project/items/{}", *uuid), &body));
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

// ---- Leaves ---------------------------------------------------------------------

bool names_cart(const Call& c) {
    const Target& t = c.target;
    return t.slot || !t.value("<slot>").empty() || !t.value("<p.c>").empty() || !t.value("<p>").empty();
}

// What a cue or cart leaf reads about.
struct Subject {
    bool           cart = false;
    const json*    entry = nullptr;   // a cart: the summary's, or nullptr when the cart is empty
    bool           tab = false;       // a cart that plays a playlist tab
    std::string    uuid;              // the cue; "" for an empty cart or a tab
    const CueInfo* cue = nullptr;     // the cue in the show's document
};

std::optional<Subject> subject(const Call& c, std::string& why) {
    Subject s;
    if (names_cart(c)) {
        s.cart = true;
        const auto slot = c.show.cart_slot(c.target, why);
        if (!slot) return std::nullopt;
        const auto* carts = c.show.carts(why);
        if (!carts) return std::nullopt;
        for (const auto& k : *carts)
            if (k.slot == *slot) {
                s.entry = k.entry;
                s.tab   = k.tab;
                if (!k.tab) s.uuid = k.item_uuid;
            }
    } else {
        const auto uuid = cue_of(c, why);
        if (!uuid) return std::nullopt;
        s.uuid = *uuid;
    }
    if (s.uuid.empty()) return s;
    const Document* doc = c.show.document(why);
    if (!doc) return std::nullopt;
    s.cue = doc->find(s.uuid);
    if (!s.cue && !s.cart) {
        why = std::format("there is no cue {}", s.uuid);
        return std::nullopt;
    }
    return s;
}

// Why a cart has no cue to read a value of.
Value no_cue(const Call& c, const Subject& s) {
    if (s.tab) return Value::none(std::format("{} plays a whole playlist tab, not one cue", c.target.label));
    if (!s.entry) return Value::none(std::format("{} is empty", c.target.label));
    return Value::none(std::format("{}'s cue isn't in the show", c.target.label));
}

// The leaf's name: the address past its placeholder ("elapsed/text").
std::string leaf_name(const Address& a) {
    std::string out;
    for (const auto& p : a.parts) {
        if (p.placeholder) {
            out.clear();
            continue;
        }
        out += (out.empty() ? "" : "/") + p.text;
    }
    return out;
}

// A cue's transport, as the summary's playing[] has it.
std::string transport_of(const json& summary, const Subject& s) {
    if (s.tab) return s.entry && s.entry->value("playing", false) ? "playing" : "stopped";
    if (s.uuid.empty()) return "stopped";
    const json* p = on_air(summary, s.uuid);
    const std::string t = p ? text_of(*p, "transport") : std::string{};
    return t.empty() ? "stopped" : t;
}

double number_in(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return 0;
    const double v = it->get<double>();
    return std::isfinite(v) ? v : 0;
}

// Elapsed, remaining and length, in seconds: the summary's for a cue on air;
// none of its trimmed length for one that is stopped.
struct Times {
    double elapsed = 0, remaining = 0, duration = 0;
};
Times times_of(const json& summary, const Subject& s) {
    if (const json* p = on_air(summary, s.uuid))
        return {number_in(*p, "elapsedSec"), number_in(*p, "remainingSec"), number_in(*p, "durationSec")};
    const double length = trimmed_length(s.cue->duration, s.cue->in_point, s.cue->out_point);
    return {0, length, length};
}

Value read_field(const Call& c) {
    std::string why;
    const auto s = subject(c, why);
    if (!s) return Value::fail(why);
    const std::string field = c.address.entry.value("field", std::string{});
    if (s->cart) {
        // The wall's own: a tab's name and colour, or the cue's.
        if (!s->entry) return text_value("");
        return text_value(text_of(*s->entry, field == "displayName" ? "name" : "color"));
    }
    return text_value(field == "displayName" ? s->cue->name : s->cue->color);
}

Outcome write_field(const Call& c, const json& v) {
    return item_patch(c, json{{c.address.entry.value("field", std::string{"displayName"}), v}});
}

Value read_volume(const Call& c) {
    std::string why;
    const auto s = subject(c, why);
    if (!s) return Value::fail(why);
    if (!s->cue) return no_cue(c, *s);
    return real_value(volume_db(s->cue->volume));
}

Outcome write_volume(const Call& c, const json& v) {
    // Stored as the desktop stores it: linear, 0 to 2 (+6 dB).
    const double linear = std::clamp(db_to_volume(v.get<double>()), 0.0, 2.0);
    return item_patch(c, json{{"volume", linear}});
}

Value read_state(const Call& c) {
    std::string why;
    const auto s = subject(c, why);
    if (!s) return Value::fail(why);
    const std::string name = leaf_name(c.address);
    if (name == "id") return text_value(s->cart ? (s->entry ? text_of(*s->entry, "itemUuid") : "") : s->uuid);
    if (name == "type") return text_value(s->cart ? (s->entry ? text_of(*s->entry, "type") : "") : s->cue->type);
    const json* summary = c.show.summary(why);
    if (!summary) return Value::fail(why);
    const std::string transport = transport_of(*summary, *s);
    if (name == "transport") return text_value(transport);
    if (name == "playing") return bool_value(transport == "playing" || transport == "fading_in" || transport == "fading_out");
    if (name == "paused") return bool_value(transport == "paused");
    if (name == "armed") {
        const auto next = summary->find("next");
        return bool_value(next != summary->end() && next->is_object() && text_of(*next, "source") == "override" &&
                          text_of(*next, "itemUuid") == s->uuid);
    }
    if (name == "selected") {
        const json* sel = c.show.get("/api/selection", "the selection", why);
        if (!sel) return Value::fail(why);
        return bool_value(!s->uuid.empty() && text_of(*sel, "itemUuid") == s->uuid);
    }
    if (name == "duration") {
        if (!s->cue) return no_cue(c, *s);
        return real_value(times_of(*summary, *s).duration);
    }
    return Value::fail("LivePlay's OSC interface has no cue value " + name);
}

Value read_number(const Call& c) {
    std::string why;
    const auto s = subject(c, why);
    if (!s) return Value::fail(why);
    if (s->cue->index.empty()) return text_value("");   // a cart-only cue
    const auto n = c.show.number_of(s->cue->index, why);
    if (!n) return Value::fail(why);
    return text_value(*n);
}

Value read_time(const Call& c) {
    std::string why;
    const auto s = subject(c, why);
    if (!s) return Value::fail(why);
    if (!s->cue) return no_cue(c, *s);
    const json* summary = c.show.summary(why);
    if (!summary) return Value::fail(why);
    const Times t = times_of(*summary, *s);
    const std::string name = leaf_name(c.address);
    if (name == "elapsed") return real_value(t.elapsed);
    if (name == "remaining") return real_value(t.remaining);
    if (name == "elapsed/text") return text_value(elapsed_text(t.elapsed));
    if (name == "remaining/text") return text_value(remaining_text(t.remaining));
    return real_value(t.duration > 0 ? std::clamp(t.elapsed / t.duration, 0.0, 1.0) : 0.0);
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

    t["cue.field"]  = leaf(read_field, write_field);
    t["cue.volume"] = leaf(read_volume, write_volume);
    t["cue.time"]   = leaf(read_time);
    // The number has a reader of its own; the rest of the state shares one.
    t["cue.state"] = leaf([](const Call& c) {
        return leaf_name(c.address) == "number" ? read_number(c) : read_state(c);
    });
}

} // namespace liveplay::plugins::osc

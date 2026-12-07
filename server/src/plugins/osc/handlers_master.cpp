// =============================================================================
// plugins/osc/handlers_master.cpp — the master and Preview commands
// -----------------------------------------------------------------------------
// The master's gain nudges, limiter and ceiling; Preview's stop and mono
// check.
//
// Their leaves: the master's gain (and its fader position), the limiter and
// each hardware output's trim, as their routes report them; what Preview is
// auditioning (GET /api/preview), and its mono check, which is the Preview
// bus's monoCheck. The gain and fader are continuous: read here, written by
// WP9.
// =============================================================================
#include "handlers.hpp"

#include "values.hpp"

#include <algorithm>
#include <charconv>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

Outcome post(const Call& c, std::string_view path, const json& body) {
    return from_api(c.api.request("POST", path, &body));
}

std::string last_part(const Address& a) { return a.parts.empty() ? std::string{} : a.parts.back().text; }

double number_in(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : 0.0;
}

Value read_gain(const Call& c) {
    std::string why;
    const json* r = c.show.get("/api/master/gain", "the master's gain", why);
    if (!r) return Value::fail(why);
    const double db = number_in(*r, "db");
    return last_part(c.address) == "fader" ? real_value(fader_position(db)) : real_value(db);
}

Value read_limiter(const Call& c) {
    std::string why;
    const json* r = c.show.get("/api/master/limiter", "the limiter", why);
    if (!r) return Value::fail(why);
    return bool_value(r->value("enabled", false));
}

// /liveplay/master/channel/<out>/trim: output 1 is the API's channel 0 (D-25).
std::optional<int> output_of(const Call& c, std::string& why) {
    const std::string spelled = c.target.value("<out>");
    int out = 0;
    const auto [end, ec] = std::from_chars(spelled.data(), spelled.data() + spelled.size(), out);
    const json* s = c.show.summary(why);
    if (!s) return std::nullopt;
    int outputs = 0;
    if (const auto server = s->find("server"); server != s->end() && server->is_object())
        outputs = static_cast<int>(number_in(*server, "masterChannels"));
    if (ec != std::errc{} || end != spelled.data() + spelled.size() || out < 1 || out > outputs) {
        why = std::format("LivePlay has {} master outputs; there is no output {}", outputs, spelled);
        return std::nullopt;
    }
    return out - 1;
}

Value read_trim(const Call& c) {
    std::string why;
    const auto ch = output_of(c, why);
    if (!ch) return Value::fail(why);
    const json* r = c.show.get(std::format("/api/master/channels/{}/gain", *ch), "the output's trim", why);
    if (!r) return Value::fail(why);
    return real_value(number_in(*r, "db"));
}

Outcome write_trim(const Call& c, const json& v) {
    std::string why;
    const auto ch = output_of(c, why);
    if (!ch) return Outcome::error(why);
    return post(c, std::format("/api/master/channels/{}/gain", *ch), json{{"db", v}});
}

Value read_preview(const Call& c) {
    std::string why;
    const json* r = c.show.get("/api/preview", "Preview", why);
    if (!r) return Value::fail(why);
    const std::string leaf = last_part(c.address);
    if (leaf == "active") return bool_value(r->value("active", false));
    const std::string uuid = text_of(*r, "itemUuid");
    if (leaf == "id") return text_value(uuid);
    if (uuid.empty()) return text_value("");
    const Document* doc = c.show.document(why);
    if (!doc) return Value::fail(why);
    const CueInfo* cue = doc->find(uuid);
    if (!cue || cue->index.empty()) return text_value("");
    const auto n = c.show.number_of(cue->index, why);
    return n ? text_value(*n) : Value::fail(why);
}

Value read_mono(const Call& c) {
    std::string why;
    const auto* buses = c.show.buses(why);
    if (!buses) return Value::fail(why);
    for (const auto& b : *buses)
        if (b.preview) return bool_value(b.mono_check);
    return Value::fail("no bus holds the preview role");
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

    // Continuous (§3.8): WP9 writes them.
    t["master.gain"]    = leaf(read_gain);
    t["master.fader"]   = leaf(read_gain);
    t["master.limiter"] = leaf(read_limiter, [](const Call& c, const json& v) {
        return post(c, "/api/master/limiter", json{{"enabled", v}});
    });
    t["master.trim"]   = leaf(read_trim, write_trim);
    t["preview.read"]  = leaf(read_preview);
    t["preview.mono"]  = leaf(read_mono, [](const Call& c, const json& v) {
        return post(c, "/api/preview/mono", json{{"mono", v}});
    });
}

} // namespace liveplay::plugins::osc

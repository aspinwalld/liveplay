// =============================================================================
// plugins/osc/handlers_bus.cpp — the bus toggles, and the bus leaves
// -----------------------------------------------------------------------------
// /liveplay/bus/<bus>/… names a bus by its number, or by the master and
// preview roles; /liveplay/bus_id/<id>/… by its id (D-26). Mute and PFL toggle
// through the WebSocket commands, which toggle when given no state, so there
// is no read and no race with another operator.
//
// Each bus leaf reads the field osc.json names in the bus as GET /api/buses
// has it: "sends[]" is the send to the address's <dest>, "eq[]" its band
// (band 1 is eq[0], D-25), and a fader is the level's position on the
// desktop's travel (D-08). A send the bus doesn't have, or a band past its
// last, is nothing to read: a pattern passes over it.
//
// The discrete ones are written here (§3.8): a field PATCH /api/buses/<id>
// takes as it is (number, name, colour, mute), the output with the half of
// it that isn't written kept as it is (a new type goes to its own target: the
// master bus, or the output the master bus plays to; a bus that goes nowhere
// takes a type before a target), a send's tap as the whole list of
// sends with that one changed (the route takes the list), a DSP switch or EQ
// type as the part of the DSP object that holds it (an EQ band as a list
// reaching it, the bands before it left as they are; the band after the last
// adds one), and PFL through its own route. The ones that keep what they
// don't write read the bus first, so a change another operator makes to the
// rest of it between the two is lost, as it would be from the desktop. The
// continuous ones (gain, fader, pan, send levels, DSP values) are WP9's.
// =============================================================================
#include "handlers.hpp"

#include "values.hpp"

#include <algorithm>
#include <charconv>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

// The bus a target names: the one a pattern found, the id the address
// spelled (the command says if there is no such bus), or a number or role.
std::optional<std::string> bus_of(const Call& c, std::string& why) {
    if (!c.target.bus_id.empty()) return c.target.bus_id;
    if (const auto id = c.target.value("<id>"); !id.empty()) return id;
    return c.show.bus_id(c.target.value("<bus>"), why);
}

// The bus, as GET /api/buses has it; `id` is set to its id.
const json* bus_body(const Call& c, std::string& id, std::string& why) {
    const auto b = bus_of(c, why);
    if (!b) return nullptr;
    const BusInfo* info = c.show.bus(*b, why);
    if (!info || !info->body) return nullptr;
    id = *b;
    return info->body;
}

// "bus 3" or "bus main-left": the bus as the address spelled it.
std::string bus_label(const Call& c) {
    const auto b = c.target.value("<bus>");
    return "bus " + (b.empty() ? c.target.value("<id>") : b);
}

// A send's destination bus, from the target or the address.
std::optional<std::string> dest_of(const Call& c, std::string& why) {
    if (!c.target.dest_id.empty()) return c.target.dest_id;
    return c.show.bus_id(c.target.value("<dest>"), why);
}

// An EQ band, zero-based.
std::optional<std::size_t> band_of(const Call& c, std::string& why) {
    const std::string spelled = c.target.value("<band>");
    int band = 0;
    const auto [end, ec] = std::from_chars(spelled.data(), spelled.data() + spelled.size(), band);
    if (ec != std::errc{} || end != spelled.data() + spelled.size() || band < 1 || band > kMaxEqBands) {
        why = std::format("there is no EQ band {}: a bus has at most {}", spelled, kMaxEqBands);
        return std::nullopt;
    }
    return static_cast<std::size_t>(band - 1);
}

std::size_t eq_bands(const json& bus) {
    const auto dsp = bus.find("dsp");
    if (dsp == bus.end() || !dsp->is_object()) return 0;
    const auto eq = dsp->find("eq");
    return eq != dsp->end() && eq->is_array() ? eq->size() : 0;
}

// The leaf's field in the bus. nullptr, with why, when it isn't there;
// `absent` when that is because the bus has no such send or band.
const json* locate(const Call& c, const json& bus, std::string& why, bool& absent) {
    const std::string field = c.address.entry.value("field", std::string{});
    const json* at = &bus;
    std::size_t from = 0;
    while (from <= field.size()) {
        const auto dot = field.find('.', from);
        std::string part = field.substr(from, dot == std::string::npos ? std::string::npos : dot - from);
        from = dot == std::string::npos ? field.size() + 1 : dot + 1;
        const bool list = part.ends_with("[]");
        if (list) part.resize(part.size() - 2);
        const auto it = at->is_object() ? at->find(part) : at->end();
        if (!at->is_object() || it == at->end() || (list && !it->is_array())) {
            why = std::format("LivePlay's {} has no {}", bus_label(c), field);
            return nullptr;
        }
        at = &*it;
        if (!list) continue;
        if (part == "sends") {
            const auto dest = dest_of(c, why);
            if (!dest) return nullptr;
            const auto send = std::find_if(at->begin(), at->end(), [&](const json& s) { return text_of(s, "id") == *dest; });
            if (send == at->end()) {
                absent = true;
                why = std::format("{} doesn't send to bus {}", bus_label(c), c.target.value("<dest>"));
                return nullptr;
            }
            at = &*send;
        } else {
            const auto band = band_of(c, why);
            if (!band) return nullptr;
            if (*band >= at->size()) {
                absent = true;
                why = std::format("{} has {} EQ band{}", bus_label(c), at->size(), at->size() == 1 ? "" : "s");
                return nullptr;
            }
            at = &(*at)[*band];
        }
    }
    return at;
}

Value read_bus(const Call& c) {
    std::string why, id;
    const json* bus = bus_body(c, id, why);
    if (!bus) return Value::fail(why);
    bool absent = false;
    const json* v = locate(c, *bus, why, absent);
    if (!v) return absent ? Value::none(why) : Value::fail(why);
    if (c.address.handler == "bus.fader" || c.address.handler == "bus.send_fader") {
        if (!v->is_number()) return Value::fail(std::format("LivePlay's {} has no level", bus_label(c)));
        return real_value(fader_position(v->get<double>()));
    }
    return json_value(*v, c.address.entry.value("type", std::string{"any"}));
}

Outcome patch(const Call& c, const std::string& id, const json& body) {
    if (!path_safe(id))
        return Outcome::error(std::format("bus {} has a character LivePlay can't send in a request path", id));
    return from_api(c.api.request("PATCH", "/api/buses/" + id, &body));
}

Outcome write_bus(const Call& c, const json& v) {
    std::string why, id;
    const json* bus = bus_body(c, id, why);
    if (!bus) return Outcome::error(why);
    const std::string field = c.address.entry.value("field", std::string{});
    if (c.address.handler == "bus.pfl") {
        if (!path_safe(id))
            return Outcome::error(std::format("bus {} has a character LivePlay can't send in a request path", id));
        const json body{{"pfl", v}};
        return from_api(c.api.request("POST", "/api/buses/" + id + "/pfl", &body));
    }
    if (field == "output.type" || field == "output.target") {
        // The route takes both halves: the one not written stays as it is.
        const auto out = bus->find("output");
        json o{{"type", out != bus->end() && out->is_object() ? out->value("type", json(nullptr)) : json(nullptr)},
               {"target", out != bus->end() && out->is_object() ? out->value("target", json(nullptr)) : json(nullptr)}};
        if (field == "output.target") {
            // LivePlay drops a target sent with "none": say so, not "ok".
            if (o["type"] == "none")
                return Outcome::error(std::format("{} goes to no output: write its output/type (bus or output) first",
                                                  bus_label(c)));
            o["target"] = v;
        } else if (o["type"] != v) {
            // A new kind: the old target means nothing to it, and LivePlay
            // refuses "bus" or "output" with none. The bus goes to the
            // kind's own: the master bus, or the output the master bus plays
            // to. Write output/target after this to choose another.
            const auto* list = c.show.buses(why);
            if (!list) return Outcome::error(why);
            const auto master = std::find_if(list->begin(), list->end(), [](const BusInfo& b) { return b.master; });
            json target = nullptr;
            if (v == "bus" && master != list->end()) {
                target = master->id;
            } else if (v == "output" && master != list->end() && master->body) {
                const auto mo = master->body->find("output");
                if (mo != master->body->end() && mo->is_object()) target = mo->value("target", json(nullptr));
            }
            o = json{{"type", v}, {"target", target}};
        }
        // The route reads a target as text: none is sent without one.
        if (o["target"].is_null()) o.erase("target");
        return patch(c, id, json{{"output", o}});
    }
    if (field == "sends[].tap") {
        const auto dest = dest_of(c, why);
        if (!dest) return Outcome::error(why);
        json sends = bus->value("sends", json::array());
        bool found = false;
        for (auto& s : sends)
            if (text_of(s, "id") == *dest) {
                s["tap"] = v;
                found = true;
            }
        if (!found)
            return Outcome::error(std::format("{} doesn't send to bus {}", bus_label(c), c.target.value("<dest>")));
        return patch(c, id, json{{"sends", sends}});
    }
    if (field.starts_with("dsp.eq[].")) {
        const auto band = band_of(c, why);
        if (!band) return Outcome::error(why);
        const std::size_t bands = eq_bands(*bus);
        if (*band > bands)
            return Outcome::error(std::format("{} has {} EQ band{}: the next one it can have is band {}", bus_label(c),
                                              bands, bands == 1 ? "" : "s", bands + 1));
        // The bands before it as they are: an empty object changes nothing.
        json eq = json::array();
        for (std::size_t k = 0; k < *band; ++k) eq.push_back(json::object());
        eq.push_back(json{{field.substr(std::string_view{"dsp.eq[]."}.size()), v}});
        return patch(c, id, json{{"dsp", {{"eq", eq}}}});
    }
    if (field.starts_with("dsp.")) {
        // "dsp.gate.on" → {"dsp": {"gate": {"on": v}}}: the route merges a part.
        json part = v;
        std::string path = field.substr(4);
        for (auto dot = path.rfind('.'); dot != std::string::npos; dot = path.rfind('.')) {
            part = json{{path.substr(dot + 1), part}};
            path.resize(dot);
        }
        return patch(c, id, json{{"dsp", {{path, part}}}});
    }
    return patch(c, id, json{{field, v}});
}

Handler toggle(const char* type) {
    return [type](const Call& c) {
        std::string why;
        const auto id = bus_of(c, why);
        if (!id) return Outcome::error(why);
        return from_api(c.api.command(json{{"type", type}, {"busId", *id}}));
    };
}

} // namespace

void add_bus_handlers(HandlerTable& t) {
    t["bus.mute_toggle"] = toggle("bus_mute");
    t["bus.pfl_toggle"]  = toggle("bus_pfl");
    t["bus.pfl_clear"]   = [](const Call& c) {
        const json body = json::object();
        return from_api(c.api.request("POST", "/api/buses/pfl/clear", &body));
    };

    // The continuous ones are read here; WP9 writes them.
    for (const char* name : {"bus.gain", "bus.fader", "bus.pan", "bus.send_level", "bus.send_fader"})
        t[name] = leaf(read_bus);
    for (const char* name : {"bus.field", "bus.mute", "bus.pfl", "bus.send_tap", "bus.dsp"})
        t[name] = leaf(read_bus, write_bus);
}

} // namespace liveplay::plugins::osc

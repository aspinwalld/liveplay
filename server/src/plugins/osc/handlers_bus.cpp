// =============================================================================
// plugins/osc/handlers_bus.cpp — the bus toggles
// -----------------------------------------------------------------------------
// /liveplay/bus/<bus>/… names a bus by its number, or by the master and
// preview roles; /liveplay/bus_id/<id>/… by its id (D-26). Mute and PFL toggle
// through the WebSocket commands, which toggle when given no state, so there
// is no read and no race with another operator. The bus's values (gain, pan,
// DSP…) are leaves (WP7, WP9).
// =============================================================================
#include "handlers.hpp"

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
}

} // namespace liveplay::plugins::osc

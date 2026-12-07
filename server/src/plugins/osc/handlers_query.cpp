// =============================================================================
// plugins/osc/handlers_query.cpp — the structured reads
// -----------------------------------------------------------------------------
// /liveplay/state, /buses, /cart/pages, /tabs, /engine/stats and /health are
// the routes their osc.json entries cover, asked as the client; /cuelist is
// the playlist flattened (each cue's on-screen number, uuid, name, type,
// colour and trimmed length); /whoami is this OSC client as LivePlay sees it
// (D-38). Each answers on /liveplay/reply/<address> with
// {"address", "status": "ok", "data"} whatever alwaysReply says (§3.4), and
// takes no arguments. A big one (a long show's cuelist) won't fit a UDP
// packet: the client is told to ask over TCP.
// =============================================================================
#include "handlers.hpp"

#include "replies.hpp"
#include "settings.hpp"
#include "values.hpp"

#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

Outcome answer(const Call& c, json data) {
    Outcome o;
    o.answer = reply_message(c.message.address, "ok", data);
    return o;
}

Handler query(const char* path) {
    return [path](const Call& c) {
        if (!c.message.args.empty()) return Outcome::error(c.message.address + " takes no arguments");
        const ApiResponse r = c.api.request("GET", path);
        Outcome o = from_api(r);
        if (!o.good()) return o;
        return answer(c, r.body);
    };
}

} // namespace

void add_query_handlers(HandlerTable& t) {
    t["query.state"]        = query("/api/state/summary");
    t["query.buses"]        = query("/api/buses");
    t["query.cart_pages"]   = query("/api/cart/pages");
    t["query.tabs"]         = query("/api/project/tabs");
    t["query.engine_stats"] = query("/api/engine/stats");
    t["query.health"]       = query("/api/health");

    t["query.cuelist"] = [](const Call& c) {
        if (!c.message.args.empty()) return Outcome::error(c.message.address + " takes no arguments");
        std::string why;
        const Document* doc = c.show.document(why);
        if (!doc) return Outcome::error(why);
        json list = json::array();
        for (const auto& cue : doc->cues)
            list.push_back({
                {"number", cue_number(cue.index, doc->display_start)},
                {"id", cue.uuid},
                {"name", cue.name},
                {"type", cue.type},
                {"color", cue.color},
                {"duration", trimmed_length(cue.duration, cue.in_point, cue.out_point)},
            });
        return answer(c, std::move(list));
    };

    // GET /api/whoami's keys, for this client rather than the plugin's own
    // connection: its address, and whether that is this computer; then how
    // it reaches OSC, its role, whether it has connected with an API token,
    // and whether LivePlay's login is on.
    t["query.whoami"] = [](const Call& c) {
        if (!c.message.args.empty()) return Outcome::error(c.message.address + " takes no arguments");
        return answer(c, json{
                             {"clientIp", c.who.ip},
                             {"isLocal", c.who.local},
                             {"transport", c.who.transport == Transport::tcp ? "tcp" : "udp"},
                             {"role", std::string{role_name(c.who.role)}},
                             {"connected", !c.who.token.empty()},
                             {"login", c.api.login()},
                         });
    };
}

} // namespace liveplay::plugins::osc

// ============================================================================
// osc_address_test.cpp — standalone assertions for the OSC address map, the
// handlers and the tunnel (server/src/plugins/osc/address_map.hpp,
// space.hpp, handlers.hpp, dispatch.hpp).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned (docs/osc/OSC_DEV_GUIDE.md §3.1, §3.3, §3.5, §5.2; D-12, D-24, D-26):
//   * the embedded osc.json parses, and a literal address finds its one entry
//     and what its placeholders stood for; a cart named without its page,
//     another case or a bad cue number find nothing;
//   * the map and this build agree on every handler, and the check names
//     what differs either way;
//   * which entries a pattern could reach agrees with the pattern matcher;
//   * the tunnel refuses everything control_server.cpp's
//     api_token_forbidden() and Admin rules refuse (read from the source),
//     /api/osc, paths that could be read two ways, routes the catalog
//     doesn't have, and anything but a GET that changes nothing for the
//     read role;
//   * each command handler sends the request its covers name, with the
//     client's token, the fade and the timeout, through a fake API, and cue
//     numbers, shortcut words, carts and buses resolve against a fake show.
// ============================================================================
#include "address_map.hpp"
#include "dispatch.hpp"
#include "handlers.hpp"
#include "space.hpp"

#include "liveplay/osc/pattern.hpp"

#include <algorithm>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>

#ifndef LIVEPLAY_SOURCE_DIR
#error "LIVEPLAY_SOURCE_DIR must name server/"
#endif

using namespace liveplay::plugins::osc;
using liveplay::osc::Arg;
using liveplay::osc::Message;
using liveplay::plugins::ApiClient;
using liveplay::plugins::ApiResponse;
using json = nlohmann::json;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}
static bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// ---- A fake API with a fake show -------------------------------------------------

class FakeApi final : public ApiClient {
public:
    struct Req {
        std::string method, path, bearer;
        std::optional<json> body;
        std::optional<std::chrono::milliseconds> timeout;
    };
    std::vector<Req>  requests;
    std::vector<json> commands;
    std::vector<std::string> command_bearers;
    std::map<std::string, ApiResponse> answers;   // "GET /api/state/summary"

    ApiResponse request(std::string_view method, std::string_view path, const json* body, std::string_view bearer,
                        std::optional<std::chrono::milliseconds> timeout) override {
        requests.push_back({std::string{method}, std::string{path}, std::string{bearer},
                            body ? std::optional<json>{*body} : std::nullopt, timeout});
        const auto it = answers.find(std::string{method} + " " + std::string{path});
        if (it != answers.end()) return it->second;
        return {200, json{{"ok", true}}, {}};
    }
    ApiResponse command(const json& m, std::string_view bearer) override {
        commands.push_back(m);
        command_bearers.emplace_back(bearer);
        return {200, nullptr, {}};
    }
    liveplay::plugins::FrameSubscription on_frame(std::function<void(std::string)>) override {
        return {nullptr, [](void*) {}};
    }
    bool auth_required() override { return true; }
    std::optional<bool> token_is_api(std::string_view) override { return true; }

    // The actions: every request but the show's reads.
    std::vector<Req> acts() const {
        std::vector<Req> out;
        for (const auto& r : requests)
            if (r.method != "GET") out.push_back(r);
        return out;
    }
};

// Cue numbers start at 1 here: 1 (u-1), 2 (the group g-1), 2.1 (u-2), 3 (u-3).
static void fake_show(FakeApi& api) {
    api.answers["GET /api/project/header"] = {200, json{{"settings", {{"indexDisplayStart", 1}}}}, {}};
    api.answers["GET /api/project/items?offset=0&limit=1000"] = {
        200,
        json{{"total", 3},
             {"items",
              json::array({{{"uuid", "u-1"}, {"type", "audio"}},
                           {{"uuid", "g-1"}, {"type", "group"}, {"children", json::array({{{"uuid", "u-2"}, {"type", "audio"}}})}},
                           {{"uuid", "u-3"}, {"type", "audio"}}})}},
        {}};
    api.answers["GET /api/state/summary"] = {
        200,
        json{{"selection", {{"itemUuid", "u-3"}}},
             {"next", {{"itemUuid", "u-1"}}},
             // u-3 was fired last but is paused: Stop Current takes u-1.
             {"playing", json::array({{{"itemUuid", "u-1"}, {"transport", "playing"}, {"triggerSeq", 4}},
                                      {{"itemUuid", "u-3"}, {"transport", "paused"}, {"triggerSeq", 9}}})},
             {"cart", json::array({{{"slot", 0}, {"page", 0}, {"cart", 0}, {"itemUuid", "u-2"}},
                                   {{"slot", 64}, {"page", 1}, {"cart", 0}, {"itemUuid", "tab-1"}, {"type", "tab"}}})},
             {"buses", json::array({{{"id", "b-7"}, {"number", 7}, {"order", 2}},
                                    {{"id", "b-master"}, {"number", 1}, {"order", 0}, {"master", true}},
                                    {{"id", "b-prev"}, {"number", 2}, {"order", 1}, {"preview", true},
                                     {"monoCheck", true}}})}},
        {}};
    // The buses as GET /api/buses has them (the summary's are its compact copy).
    api.answers["GET /api/buses"] = {200, api.answers["GET /api/state/summary"].body["buses"], {}};
    api.answers["GET /api/project/tabs"] = {
        200, json{{"cartPages", json::array({{{"slotBase", 0}, {"size", 16}}, {{"slotBase", 64}, {"size", 8}}})},
                  {"limits", {{"defaultCartsPerPage", 16}}}},
        {}};
}

struct Rig {
    FakeApi api;
    const AddressMap& map = AddressMap::embedded();
    HandlerTable table = handler_table();
    Who who{1, Transport::udp, Role::control, "client-token", "test client", false, "127.0.0.1", true};

    Rig() { fake_show(api); }

    // One literal address through its handler, as the dispatcher would run it.
    Outcome run(const std::string& address, std::vector<Arg> args = {}) {
        const auto match = map.find(address);
        if (!match) return Outcome::error("the map has no " + address);
        const Address& a = *match->address;
        ParseResult p;
        if (a.kind == Kind::trigger) p = parse_trigger(args, a.params);
        else if (a.kind == Kind::value) p = parse_value(args, a.args, a.params);
        if (!p.ok()) return Outcome::error("arguments: " + p.error);
        const Message m{address, args};
        Show show{api};
        ClientApi client{api, who.token};
        const Target t = literal_target(*match);
        const Call c{map, who, a, m, p.parsed, t, client, show};
        return table.at(a.handler)(c);
    }
};

static Arg s(const char* v) { return Arg::string(v); }
static Arg f(float v) { return Arg::real(v); }

// The only action the last run took: "POST /api/x {body} 25000".
static std::string act(const FakeApi& api) {
    const auto acts = api.acts();
    if (acts.size() != 1) return std::format("{} actions", acts.size());
    const auto& r = acts.front();
    std::string out = r.method + " " + r.path;
    if (r.body) out += " " + r.body->dump();
    if (r.timeout) out += " " + std::to_string(r.timeout->count());
    return out;
}
static std::string command(const FakeApi& api) {
    return api.commands.size() == 1 ? api.commands.front().dump() : std::format("{} commands", api.commands.size());
}

// ---- The server's own refusals, read from its source ----------------------------------

struct Rule {
    bool        prefix = false;
    std::string text;
    bool matches(std::string_view path) const { return prefix ? path.starts_with(text) : path == text; }
};

// The rules of one function of control_server.cpp: `path == "…"` and
// `path.rfind("…", 0) == 0`, on the lines that `marker` ends.
static std::vector<Rule> rules_of(const std::string& source, const std::string& function, const char* marker) {
    std::vector<Rule> out;
    const auto start = source.find(function);
    if (start == std::string::npos) return out;
    const auto end = source.find("\n}", start);
    std::istringstream lines{source.substr(start, end - start)};
    const std::regex exact{R"re(path\s*==\s*"([^"]+)")re"}, prefix{R"re(path\.rfind\("([^"]+)",\s*0\)\s*==\s*0)re"};
    for (std::string line; std::getline(lines, line);) {
        if (line.find(marker) == std::string::npos) continue;
        for (std::sregex_iterator it{line.begin(), line.end(), exact}, e; it != e; ++it) out.push_back({false, (*it)[1]});
        for (std::sregex_iterator it{line.begin(), line.end(), prefix}, e; it != e; ++it) out.push_back({true, (*it)[1]});
    }
    return out;
}

// A concrete path for a catalog route: <string> x, <int> 1, <path> a/b.
static std::string concrete_path(const Route& r) {
    std::string out;
    for (const auto& p : r.parts) out += "/" + (p == "<string>" ? std::string{"x"} : p == "<int>" ? "1" : p == "<path>" ? "a/b" : p);
    return out;
}

int main() {
    const AddressMap& map = AddressMap::embedded();

    // ---- The map ------------------------------------------------------------------
    check("the embedded osc.json parses, mirrored forms and all", map.addresses().size() > 192,
          std::to_string(map.addresses().size()) + " addresses");
    {
        const auto m = map.find("/liveplay/go");
        check("/liveplay/go is GO", m && m->address->handler == "transport.go" && m->address->kind == Kind::trigger);
    }
    {
        const auto m = map.find("/liveplay/cue/2.35/play");
        check("a dotted cue number", m && m->address->handler == "cue.play" && m->value("<cue>") == "2.35");
        const auto sel = map.find("/liveplay/cue/selected/stop/cut");
        check("a shortcut word, and a cut", sel && sel->address->handler == "cue.stop_cut" && sel->value("<cue>") == "selected");
        const auto id = map.find("/liveplay/cue_id/0b6e-41aa/play");
        check("the uuid form", id && id->address->handler == "cue.play" && id->value("<uuid>") == "0b6e-41aa");
        check("a cue number with a word in it is no address", !map.find("/liveplay/cue/2.x/play"));
        check("nor one with an empty part", !map.find("/liveplay/cue/2./play") && !map.find("/liveplay/cue//play"));
    }
    {
        const auto pc = map.find("/liveplay/cart/2.5/play");
        const auto page = map.find("/liveplay/cart/page/2/5/play");
        const auto slot = map.find("/liveplay/cart/slot/64/play");
        check("a cart's three forms (D-24)",
              pc && page && slot && pc->address->handler == "cart.play" && page->address->handler == "cart.play" &&
                  slot->address->handler == "cart.play" && page->value("<p>") == "2" && page->value("<c>") == "5" &&
                  slot->value("<slot>") == "64");
        check("a cart without its page is no address", !map.find("/liveplay/cart/5/play"));
        check("page 0 is no page", !map.find("/liveplay/cart/0.5/play"));
    }
    {
        const auto n = map.find("/liveplay/bus/3/mute/toggle");
        const auto role = map.find("/liveplay/bus/master/mute/toggle");
        const auto id = map.find("/liveplay/bus_id/b-77/pfl/toggle");
        check("a bus by number, role and id (D-26)",
              n && role && id && n->address->handler == "bus.mute_toggle" && role->value("<bus>") == "master" &&
                  id->value("<id>") == "b-77");
    }
    {
        check("addresses are matched case-sensitively", !map.find("/liveplay/GO") && !map.find("/LivePlay/go"));
        const auto reply = map.find("/liveplay/reply/cue/2/play");
        check("a reply is LivePlay's own", reply && reply->address->kind == Kind::out && reply->address->handler == "out.reply");
        const auto api = map.find("/liveplay/api");
        check("the tunnel is one address, single", api && api->address->kind == Kind::tunnel && api->address->single);
    }
    {
        bool every = true;
        std::string which;
        for (const auto& a : map.addresses()) {
            if (std::any_of(a.parts.begin(), a.parts.end(), [](const Part& p) { return p.placeholder; })) continue;
            const auto m = map.find(a.address);
            if (!m || m->address != &a) {
                every = false;
                which = a.address;
                break;
            }
        }
        check("every address without placeholders finds itself", every, which);
    }
    {
        // D-12's verbs, and nothing else, take one target.
        std::set<std::string> single;
        for (const auto& a : map.addresses())
            if (a.single) single.insert(a.verb() == "toggle" ? a.address : a.verb());
        check("single is on play, arm, select, preview, seek, bind, load and the tunnel only",
              single == std::set<std::string>{"play", "arm", "select", "preview", "seek", "bind", "load", "api"});
    }

    // ---- Handlers: the map and the build agree --------------------------------------
    {
        const HandlerTable table = handler_table();
        const auto& own = Dispatcher::own_handlers();
        check("osc.json and this build name the same handlers", handler_disagreement(map, table, own).empty(),
              handler_disagreement(map, table, own));
        check("Dispatcher::check_handlers agrees", Dispatcher::check_handlers().empty());
        HandlerTable fewer = table;
        fewer.erase("cue.seek");
        const auto missing = handler_disagreement(map, fewer, own);
        check("a handler the map names and the build lacks is named", has(missing, "lacks") && has(missing, "cue.seek"), missing);
        HandlerTable more = table;
        more["cue.juggle"] = [](const Call&) { return Outcome::ok(); };
        const auto extra = handler_disagreement(map, more, own);
        check("a handler the build has and the map doesn't name is named",
              has(extra, "doesn't name") && has(extra, "cue.juggle"), extra);
    }

    // ---- Patterns -------------------------------------------------------------------------
    {
        // Where there are no placeholders, could_match is the matcher.
        bool agree = true;
        std::string which;
        for (const char* p : {"/liveplay/*", "/liveplay/stop_*", "//stop_all", "/liveplay/{go,panic}", "/liveplay/stop_all/*",
                              "/liveplay/[s]top_all", "//cut", "/liveplay/master/gain/?", "/liveplay/*/clear",
                              "/liveplay/select/[!n]*", "/liveplay//toggle", "//liveplay/*"}) {
            const auto pat = liveplay::osc::Pattern::compile(p);
            if (!pat) {
                agree = false;
                which = std::string{"doesn't compile: "} + p;
                continue;
            }
            for (const auto& a : map.addresses()) {
                if (std::any_of(a.parts.begin(), a.parts.end(), [](const Part& x) { return x.placeholder; })) continue;
                if (AddressMap::could_match(p, a) != pat->matches(a.address)) {
                    agree = false;
                    which = std::string{p} + " vs " + a.address;
                }
            }
        }
        check("could_match agrees with the pattern matcher on literal addresses", agree, which);
    }
    {
        const auto play = map.find("/liveplay/cue/1/play")->address;
        const auto id_play = map.find("/liveplay/cue_id/u/play")->address;
        const auto cart_play = map.find("/liveplay/cart/1.1/play")->address;
        check("a placeholder matches any part", AddressMap::could_match("/liveplay/cue/*/play", *play) &&
                                                    AddressMap::could_match("/liveplay/cue/2.?/play", *play));
        check("...but the literal parts still decide", !AddressMap::could_match("/liveplay/cue/*/play", *id_play) &&
                                                          !AddressMap::could_match("/liveplay/cue/*/stop", *play));
        check("// reaches every depth", AddressMap::could_match("//play", *play) && AddressMap::could_match("//play", *cart_play) &&
                                            AddressMap::could_match("//play", *id_play));
    }

    // ---- Resolving against the show ----------------------------------------------------
    {
        FakeApi api;
        fake_show(api);
        Show show{api};
        std::string why;
        check("cue 2.1 is u-2 when the show counts from 1", show.cue_uuid("2.1", why) == std::optional<std::string>{"u-2"}, why);
        const auto zero = show.cue_uuid("0", why);
        check("cue 0 isn't one, and the error says where numbering starts", !zero && has(why, "numbers its cues from 1"), why);
        check("selected, next and current", show.cue_uuid("selected", why) == std::optional<std::string>{"u-3"} &&
                                                show.cue_uuid("next", why) == std::optional<std::string>{"u-1"} &&
                                                show.cue_uuid("current", why) == std::optional<std::string>{"u-1"});
        check("current skips a paused cue fired later", current_cue(*show.summary(why)) == "u-1");
        check("buses by role and number", show.bus_id("master", why) == std::optional<std::string>{"b-master"} &&
                                              show.bus_id("7", why) == std::optional<std::string>{"b-7"} &&
                                              !show.bus_id("9", why));
        int reads = 0;
        for (const auto& r : api.requests) reads += r.path == "/api/state/summary";
        check("the summary is read once per message", reads == 1, std::to_string(reads));

        const auto stop = map.find("/liveplay/cue/1/stop")->address;
        const auto forms = show.concrete(*stop, why);
        std::vector<std::string> got;
        if (forms) for (const auto& [a, t] : *forms) got.push_back(a);
        check("a cue verb's concrete addresses, numbers first",
              got == std::vector<std::string>{"/liveplay/cue/1/stop", "/liveplay/cue/2/stop", "/liveplay/cue/2.1/stop",
                                              "/liveplay/cue/3/stop", "/liveplay/cue/selected/stop",
                                              "/liveplay/cue/next/stop", "/liveplay/cue/current/stop"},
              why);
        const auto mute = map.find("/liveplay/bus/1/mute/toggle")->address;
        const auto buses = show.concrete(*mute, why);
        std::vector<std::string> bus_forms;
        if (buses) for (const auto& [a, t] : *buses) bus_forms.push_back(a);
        check("a bus verb's, in mixer order, roles beside numbers",
              bus_forms == std::vector<std::string>{"/liveplay/bus/1/mute/toggle", "/liveplay/bus/master/mute/toggle",
                                                    "/liveplay/bus/2/mute/toggle", "/liveplay/bus/preview/mute/toggle",
                                                    "/liveplay/bus/7/mute/toggle"});
    }

    // ---- The tunnel ---------------------------------------------------------------------
    {
        std::ifstream in{std::string{LIVEPLAY_SOURCE_DIR} + "/src/net/control_server.cpp", std::ios::binary};
        std::stringstream text;
        text << in.rdbuf();
        const std::string source = text.str();
        auto rules = rules_of(source, "static bool api_token_forbidden(", "return true");
        const auto admin = rules_of(source, "static AuthGuard::Access access_for(", "Access::Admin");
        check("api_token_forbidden()'s rules are read from control_server.cpp", rules.size() >= 12,
              std::to_string(rules.size()) + " rules");
        check("...and access_for()'s Admin rules", admin.size() >= 8, std::to_string(admin.size()) + " rules");
        rules.insert(rules.end(), admin.begin(), admin.end());
        // Every catalog route either rule set reaches is refused, for its method.
        int probed = 0;
        std::string leak;
        for (const auto& r : map.routes()) {
            const std::string path = concrete_path(r);
            if (!std::any_of(rules.begin(), rules.end(), [&](const Rule& x) { return x.matches(path); })) continue;
            ++probed;
            const auto why = tunnel_refusal(map, r.method, path, Role::control);
            if (!has(why, "isn't reachable over OSC") && !has(why, "OSC interface's own")) leak += " " + r.key;
        }
        check("the tunnel refuses every route the server keeps from API tokens and non-admins", leak.empty() && probed >= 25,
              std::to_string(probed) + " routes;" + leak);
        // And each rule's own path, by any method, whether or not the catalog has it.
        std::string through;
        for (const auto& x : rules)
            for (const std::string& path : {x.text, x.text + "/x"})
                for (const char* method : {"GET", "POST", "PUT", "PATCH", "DELETE"})
                    if (tunnel_refusal(map, method, path, Role::control).empty()) through += " " + std::string{method} + " " + path;
        check("...and every path the rules name, by any method", through.empty(), through);
    }
    {
        const auto ok = [&](const char* m, const char* p, Role role = Role::control) {
            return tunnel_refusal(map, m, p, role).empty();
        };
        check("a GET of the state goes through", ok("GET", "/api/state/summary"));
        check("the method in any case", ok("get", "/api/state/summary") && ok("Post", "/api/selection"));
        check("a query string is the API's", ok("GET", "/api/project/items?offset=0&limit=10"));
        check("<int> and <string> parts", ok("DELETE", "/api/project/cart/12") && ok("POST", "/api/project/items/u-1/stop"));
        check("HEAD and OPTIONS are not methods it takes", !ok("HEAD", "/api/state/summary") && !ok("OPTIONS", "/api/state/summary"));
        check("only /api/", !ok("GET", "/static/index.html") && !ok("GET", "api/state/summary"));
        check("never /api/osc", has(tunnel_refusal(map, "GET", "/api/osc/status", Role::control), "own routes") &&
                                    !ok("GET", "/api/osc") && !ok("PATCH", "/api/osc/settings"));
        bool two_ways = true;
        for (const char* p : {"/api/project/items/u%2D1/stop", "/api/project//items", "/api/state/summary/",
                              "/api/project/../tokens", "/api/./tokens", "/api/x\\y", "/api/state summary",
                              "/api/state/summary#top", "/api/project/items/\xc3\xa9/stop"})
            two_ways = two_ways && !ok("POST", p) && !ok("GET", p);
        check("a path that could be read two ways is refused", two_ways);
        check("a route the catalog doesn't have is refused, not tried",
              has(tunnel_refusal(map, "GET", "/api/nope", Role::control), "has no route") &&
                  !ok("DELETE", "/api/project/cart/x") && !ok("PUT", "/api/state/summary"));
        check("PUT /api/events/connections is excluded", !ok("PUT", "/api/events/connections"));
        bool read_denied = false;
        const auto why = tunnel_refusal(map, "POST", "/api/selection", Role::read, &read_denied);
        check("the read role may not POST", !why.empty() && read_denied, why);
        check("...nor GET a route that acts",
              !ok("GET", "/api/transport/go", Role::read) && !ok("GET", "/api/project/items/u-1/play", Role::read) &&
                  !ok("GET", "/api/transport/cart/0/0/play", Role::read));
        check("...but may GET the rest", ok("GET", "/api/state/summary", Role::read) && ok("GET", "/api/buses/x", Role::read));
    }

    // ---- What each command sends ------------------------------------------------------
    {
        Rig r;
        r.run("/liveplay/go");
        check("GO", act(r.api) == "POST /api/transport/go {} 25000", act(r.api));
        check("...as the client, with its token", r.api.acts().front().bearer == "client-token");
    }
    {
        Rig r;
        r.run("/liveplay/stop_all");
        check("Stop All, with the show's fade", act(r.api) == "POST /api/transport/stop_all {}", act(r.api));
    }
    {
        Rig r;
        r.run("/liveplay/stop_all", {s("fade"), f(2.5f)});
        check("Stop All with fade 2.5", act(r.api) == R"(POST /api/transport/stop_all {"fade_ms":2500})", act(r.api));
    }
    {
        Rig r;
        r.run("/liveplay/stop_current/cut");
        check("Stop Current, cut", act(r.api) == R"(POST /api/transport/stop_current {"fade_ms":0})", act(r.api));
    }
    {
        Rig r;
        const auto o = r.run("/liveplay/stop_all", {s("fade"), f(-1.0f)});
        check("a negative fade is refused, nothing sent", !o.good() && r.api.acts().empty(), o.message);
    }
    {
        Rig r;
        r.run("/liveplay/select/previous", {s("scope"), s("show")});
        check("select previous across tabs", act(r.api) == R"(POST /api/selection {"delta":-1,"scope":"show"})", act(r.api));
    }
    {
        Rig r;
        r.run("/liveplay/select/step", {Arg::integer(-3)});
        check("select step -3", act(r.api) == R"(POST /api/selection {"delta":-3})", act(r.api));
    }
    {
        Rig r;
        r.run("/liveplay/selection/clear");
        check("selection clear", act(r.api) == R"(POST /api/selection {"itemUuid":""})", act(r.api));
        Rig n;
        n.run("/liveplay/next/clear");
        check("Up Next clear", command(n.api) == R"({"item_uuid":"","type":"set_next_item"})", command(n.api));
        check("...a command as the client", n.api.command_bearers.front() == "client-token");
    }
    {
        Rig r;
        r.run("/liveplay/cue/3/play");
        check("play cue 3: its index path, less the show's start",
              act(r.api) == R"(POST /api/transport/play_index {"index":[2]} 25000)", act(r.api));
        Rig g;
        g.run("/liveplay/cue/2.1/play");
        check("play cue 2.1: into the group", act(g.api) == R"(POST /api/transport/play_index {"index":[1,0]} 25000)", act(g.api));
        Rig z;
        const auto o = z.run("/liveplay/cue/0/play");
        check("play cue 0 when the show counts from 1: refused, nothing sent", !o.good() && z.api.acts().empty(), o.message);
    }
    {
        Rig r;
        r.run("/liveplay/cue/selected/play");
        check("play selected", act(r.api) == "POST /api/transport/play_selected {} 25000", act(r.api));
        Rig n;
        n.run("/liveplay/cue/next/play");
        check("play next: the summary's Up Next", act(n.api) == "POST /api/project/items/u-1/play {} 25000", act(n.api));
        Rig i;
        i.run("/liveplay/cue_id/u-3/play");
        check("play by uuid", act(i.api) == "POST /api/project/items/u-3/play {} 25000", act(i.api));
    }
    {
        Rig r;
        r.run("/liveplay/cue_id/u-2/stop", {s("fade"), f(1.5f)});
        check("stop with a fade", act(r.api) == R"(POST /api/project/items/u-2/stop {"fade_ms":1500})", act(r.api));
        Rig c;
        c.run("/liveplay/cue/1/stop/cut");
        check("stop cue 1, cut", act(c.api) == R"(POST /api/project/items/u-1/stop {"fade_ms":0})", act(c.api));
        Rig cur;
        cur.run("/liveplay/cue/current/pause");
        check("pause current", act(cur.api) == "POST /api/project/items/u-1/pause {}", act(cur.api));
    }
    {
        Rig r;
        r.run("/liveplay/cue/selected/arm");
        check("arm selected", act(r.api) == "POST /api/transport/arm_selected {}", act(r.api));
        Rig n;
        n.run("/liveplay/cue/2.1/arm");
        check("arm cue 2.1", command(n.api) == R"({"item_uuid":"u-2","type":"set_next_item"})", command(n.api));
        Rig bad;
        const auto o = bad.run("/liveplay/cue_id/zzz/arm");
        check("arming a uuid the show hasn't is refused, nothing sent",
              !o.good() && has(o.message, "no cue zzz") && bad.api.commands.empty(), o.message);
        Rig sel;
        sel.run("/liveplay/cue/3/select");
        check("select cue 3", act(sel.api) == R"(POST /api/selection {"itemUuid":"u-3"})", act(sel.api));
    }
    {
        Rig r;
        r.run("/liveplay/cue/1/preview", {s("from"), f(12.0f)});
        check("preview from 12 s", act(r.api) == R"(POST /api/preview {"itemUuid":"u-1","startSeconds":12.0} 25000)", act(r.api));
        Rig k;
        k.run("/liveplay/cue/1/seek", {f(30.0f)});
        check("seek", act(k.api) == R"(POST /api/project/items/u-1/seek {"seconds":30.0})", act(k.api));
        Rig g;
        g.run("/liveplay/cue/1/gain", {f(-6.0f)});
        check("a cue's gain", command(g.api) == R"({"db":-6.0,"item_uuid":"u-1","type":"gain"})", command(g.api));
    }
    {
        Rig r;
        r.run("/liveplay/cart/2.5/play");
        check("cart 2.5: the API's page,cart, zero-based, no reads",
              act(r.api) == "POST /api/transport/cart/1/4/play {} 25000" && r.api.requests.size() == 1, act(r.api));
        Rig p;
        p.run("/liveplay/cart/page/2/5/play");
        check("the page form", act(p.api) == "POST /api/transport/cart/1/4/play {} 25000", act(p.api));
        Rig sl;
        sl.run("/liveplay/cart/slot/64/play");
        check("the slot form", act(sl.api) == "POST /api/transport/cart/64/play {} 25000", act(sl.api));
        Rig st;
        st.run("/liveplay/cart/1.1/stop");
        check("cart stop, with the cue's own fade", act(st.api) == "POST /api/transport/cart/0/0/stop {}", act(st.api));
        Rig sf;
        sf.run("/liveplay/cart/1.1/stop", {s("fade"), f(2.0f)});
        check("cart stop with a fade: the cue's stop", act(sf.api) == R"(POST /api/project/items/u-2/stop {"fade_ms":2000})",
              act(sf.api));
        Rig sc;
        sc.run("/liveplay/cart/slot/0/stop/cut");
        check("cart stop, cut", act(sc.api) == R"(POST /api/project/items/u-2/stop {"fade_ms":0})", act(sc.api));
    }
    {
        Rig r;
        r.run("/liveplay/cart/1.1/pause");
        check("a cart takes the cue verbs", act(r.api) == "POST /api/project/items/u-2/pause {}", act(r.api));
        Rig t;
        const auto o = t.run("/liveplay/cart/2.1/pause");
        check("...not for a cart that plays a tab", !o.good() && has(o.message, "whole playlist tab") && t.api.acts().empty(),
              o.message);
        Rig e;
        const auto empty = e.run("/liveplay/cart/1.2/resume");
        check("...nor an empty one", !empty.good() && has(empty.message, "cart 1.2 is empty"), empty.message);
    }
    {
        Rig r;
        r.run("/liveplay/cart/2.3/bind", {s("3")});
        check("bind cue 3 to cart 2.3: page 2's slots start at 64",
              act(r.api) == R"(POST /api/project/cart {"itemUuid":"u-3","slot":66})", act(r.api));
        Rig u;
        u.run("/liveplay/cart/slot/5/bind", {s("u-1")});
        check("bind by uuid", act(u.api) == R"(POST /api/project/cart {"itemUuid":"u-1","slot":5})", act(u.api));
        Rig bad;
        const auto o = bad.run("/liveplay/cart/1.1/bind", {s("nope")});
        check("bind a uuid the show hasn't: refused", !o.good() && has(o.message, "no cue nope") && bad.api.acts().empty(), o.message);
        Rig beyond;
        const auto past = beyond.run("/liveplay/cart/2.9/bind", {s("1")});
        check("a cart past its page's end", !past.good() && has(past.message, "has 8 carts"), past.message);
        Rig c;
        c.run("/liveplay/cart/slot/5/clear");
        check("clear", act(c.api) == "DELETE /api/project/cart/5", act(c.api));
    }
    {
        Rig r;
        r.run("/liveplay/master/gain/-", {f(1.5f)});
        check("master gain -1.5 dB", act(r.api) == R"(POST /api/master/gain {"delta":-1.5})", act(r.api));
        Rig u;
        u.run("/liveplay/master/gain/+", {Arg::integer(2)});
        check("master gain +2 dB", act(u.api) == R"(POST /api/master/gain {"delta":2.0})", act(u.api));
        Rig l;
        l.run("/liveplay/master/limiter/toggle");
        check("limiter toggle", act(l.api) == "POST /api/master/limiter {}", act(l.api));
        Rig c;
        c.run("/liveplay/master/ceiling", {f(-1.0f)});
        check("ceiling", act(c.api) == R"(POST /api/master/ceiling {"db":-1.0})", act(c.api));
        Rig m;
        m.run("/liveplay/preview/mono/toggle");
        check("Preview mono toggle: the opposite of what the summary says",
              act(m.api) == R"(POST /api/preview/mono {"mono":false})", act(m.api));
        Rig p;
        p.run("/liveplay/preview/stop");
        check("Preview stop", act(p.api) == "DELETE /api/preview", act(p.api));
    }
    {
        Rig r;
        r.run("/liveplay/bus/master/mute/toggle");
        check("mute the master bus by its role", command(r.api) == R"({"busId":"b-master","type":"bus_mute"})", command(r.api));
        Rig n;
        n.run("/liveplay/bus/7/pfl/toggle");
        check("PFL bus 7 by its number", command(n.api) == R"({"busId":"b-7","type":"bus_pfl"})", command(n.api));
        Rig i;
        i.run("/liveplay/bus_id/b-x/mute/toggle");
        check("a bus by id goes as it is", command(i.api) == R"({"busId":"b-x","type":"bus_mute"})", command(i.api));
        Rig no;
        const auto o = no.run("/liveplay/bus/9/mute/toggle");
        check("a bus number nobody has", !o.good() && has(o.message, "no bus 9") && no.api.commands.empty(), o.message);
        Rig c;
        c.run("/liveplay/pfl/clear");
        check("PFL clear", act(c.api) == "POST /api/buses/pfl/clear {}", act(c.api));
    }
    {
        Rig r;
        r.run("/liveplay/project/load", {s("C:/Shows/a.liveplay")});
        check("load", act(r.api) == R"(POST /api/project/load {"path":"C:/Shows/a.liveplay"} 25000)", act(r.api));
        Rig e;
        const auto o = e.run("/liveplay/project/save_as", {s("")});
        check("save as needs a path", !o.good() && e.api.acts().empty(), o.message);
        Rig v;
        v.run("/liveplay/project/save");
        check("save", act(v.api) == "POST /api/project/save {}", act(v.api));
    }
    {
        Rig r;
        const auto o = r.run("/liveplay/api", {s("post"), s("/api/selection"), s(R"({"delta":1})")});
        check("the tunnel sends the request as given, waiting up to 25 s",
              act(r.api) == R"(POST /api/selection {"delta":1} 25000)", act(r.api));
        const json body = o.answer ? json::parse(o.answer->args.at(0).s) : json{};
        check("...and answers on /liveplay/reply/api with the API's status and body",
              o.answer && o.answer->address == "/liveplay/reply/api" && body["status"] == "ok" &&
                  body["data"]["http"] == 200 && body["data"]["body"]["ok"] == true,
              body.dump());
        Rig nf;
        nf.api.answers["GET /api/buses/zz"] = {404, json{{"error", "bus not found"}}, {}};
        const auto miss = nf.run("/liveplay/api", {s("GET"), s("/api/buses/zz")});
        const json mb = miss.answer ? json::parse(miss.answer->args.at(0).s) : json{};
        check("an API refusal is the client's to read", mb["status"] == "error" && mb["data"]["http"] == 404, mb.dump());
        bool both_denied = true;
        std::string seen;
        for (const int code : {401, 403}) {
            Rig no;
            no.api.answers["GET /api/buses/zz"] = {code, json{{"error", "not for this token"}}, {}};
            const auto refused = no.run("/liveplay/api", {s("GET"), s("/api/buses/zz")});
            const json b = refused.answer ? json::parse(refused.answer->args.at(0).s) : json{};
            both_denied = both_denied && b["status"] == "denied" && b["data"]["http"] == code;
            seen += b.dump() + " ";
        }
        check("...the API's 401 and 403 answer denied, with the status", both_denied, seen);
        Rig bad;
        const auto nj = bad.run("/liveplay/api", {s("POST"), s("/api/selection"), s("{delta")});
        check("a body that isn't JSON: refused, nothing sent", !nj.good() && bad.api.acts().empty(), nj.message);
        Rig fs;
        const auto fo = fs.run("/liveplay/api", {s("GET"), s("/api/fs/list")});
        check("a forbidden route: refused, nothing sent", !fo.good() && fs.api.requests.empty(), fo.message);
        Rig rd;
        rd.who.role = Role::read;
        const auto ro = rd.run("/liveplay/api", {s("POST"), s("/api/transport/go")});
        check("the read role: denied", ro.status == Outcome::Status::denied && rd.api.requests.empty(), ro.message);
    }

    // ---- What an API answer means ----------------------------------------------------
    {
        const auto e = from_api({409, json{{"error", "the Preview bus has no strip"}}, {}});
        check("an API error keeps its words and status", !e.good() && e.http == 409 && e.message == "the Preview bus has no strip");
        const auto w = from_api({400, json{{"type", "error"}, {"message", "bus_mute: not found"}}, {}});
        check("...a WebSocket command's too", w.message == "bus_mute: not found");
        const auto d = from_api({403, json{{"error", "forbidden"}}, {}});
        check("401 and 403 are denied", d.status == Outcome::Status::denied && d.http == 403);
        const auto n = from_api({0, nullptr, "timed out"});
        check("no answer may still have happened", !n.good() && has(n.message, "may or may not") && n.http == 0, n.message);
        check("a uuid goes into a path only as it is", path_safe("0b6e41aa-1c2d") && !path_safe("a%20b") &&
                                                           !path_safe("a\"b") && !path_safe(""));
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}

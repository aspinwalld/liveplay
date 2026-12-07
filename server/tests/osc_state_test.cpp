// ============================================================================
// osc_state_test.cpp — standalone assertions for the OSC state model and the
// leaves (server/src/plugins/osc/state.hpp, values.hpp, handlers*.cpp).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned (docs/osc/OSC_DEV_GUIDE.md §3.2, §3.4, §3.6; D-08, D-25, D-27, D-38):
//   * the values every leaf shares: cue numbers, trimmed lengths, time text
//     (floored tenths, h:mm:ss from an hour), dB from an item's linear volume
//     and back, fader positions;
//   * the frames the state model takes: a change to the document makes it
//     read again, and nothing else does; a meters frame never queues; a
//     malformed one is counted; past kMaxQueued everything is read again;
//     advance_pending is the wait between cues; every doc_patch but the
//     connection-scoped ones becomes /liveplay/notify/<op>, the playlist's
//     changes /liveplay/cuelist/changed, the tabs' /liveplay/tabs/changed;
//   * current (Stop Current's cue) and next (the summary's Up Next) against
//     summaries;
//   * each leaf reads what the fake API says, as its type sends it, and a
//     write sends what its route takes, then reads again; a read-only leaf,
//     a continuous one (WP9) and too many arguments are refused; empty and
//     tab carts; a send or band the bus hasn't is nothing to read;
//   * the queries answer on /liveplay/reply/<address>.
// ============================================================================
#include "address_map.hpp"
#include "handlers.hpp"
#include "space.hpp"
#include "state.hpp"
#include "values.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <format>
#include <functional>
#include <map>
#include <string>
#include <thread>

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
static bool close_to(double a, double b) { return std::abs(a - b) < 1e-4; }

// ---- A fake API with a fake show -------------------------------------------------

class FakeApi final : public ApiClient {
public:
    struct Req {
        std::string method, path;
        std::optional<json> body;
    };
    std::vector<Req> requests;
    std::map<std::string, ApiResponse> answers;   // "GET /api/state/summary"
    bool login = false;
    // Run after each request that isn't a GET: a test's show changing.
    std::function<void(FakeApi&, const Req&)> after_write;

    ApiResponse request(std::string_view method, std::string_view path, const json* body, std::string_view,
                        std::optional<std::chrono::milliseconds>) override {
        requests.push_back({std::string{method}, std::string{path}, body ? std::optional<json>{*body} : std::nullopt});
        if (method != "GET" && after_write) after_write(*this, requests.back());
        const auto it = answers.find(std::string{method} + " " + std::string{path});
        if (it != answers.end()) return it->second;
        if (method == "GET") return {404, json{{"error", "not found"}}, {}};
        return {200, json{{"ok", true}}, {}};
    }
    ApiResponse command(const json&, std::string_view) override { return {200, nullptr, {}}; }
    liveplay::plugins::FrameSubscription on_frame(std::function<void(std::string)>) override {
        return {nullptr, [](void*) {}};
    }
    bool auth_required() override { return login; }
    std::optional<bool> token_is_api(std::string_view) override { return true; }

    int count(const std::string& method, const std::string& path) const {
        int n = 0;
        for (const auto& r : requests) n += r.method == method && r.path == path;
        return n;
    }
    // The last request that wasn't a GET: "PATCH /api/x {body}".
    std::string last_write() const {
        for (auto it = requests.rbegin(); it != requests.rend(); ++it)
            if (it->method != "GET") return it->method + " " + it->path + (it->body ? " " + it->body->dump() : "");
        return "none";
    }
};

// Cue numbers start at 1: 1 (u-1), 2 (the group g-1), 2.1 (u-2), 3 (u-3);
// c-1 is cart-only. u-1 is playing, u-3 paused; u-2 is armed and selected.
static void fake_show(FakeApi& api) {
    api.answers["GET /api/project/header"] = {
        200,
        json{{"version", "2.7"},
             {"settings", {{"indexDisplayStart", 1}, {"autoSave", true}, {"stopAllFadeMs", 1500},
                           {"outputTargetLevels", {{"lufs", -23}}}}},
             {"cartOnlyItems", json::array({{{"uuid", "c-1"}, {"type", "audio"}, {"displayName", "Sting"},
                                             {"color", "#00ff00"}, {"duration", 4.0}}})}},
        {}};
    api.answers["GET /api/project/items?offset=0&limit=1000"] = {
        200,
        json{{"total", 3},
             {"items",
              json::array({{{"uuid", "u-1"}, {"type", "audio"}, {"displayName", "Intro"}, {"color", "#ff0000"},
                            {"volume", 0.5}, {"duration", 30.0}, {"inPoint", 2.0}, {"outPoint", 22.0}},
                           {{"uuid", "g-1"}, {"type", "group"}, {"displayName", "Act 1"},
                            {"children", json::array({{{"uuid", "u-2"}, {"type", "audio"}, {"displayName", "Rain"},
                                                       {"duration", 12.5}}})}},
                           {{"uuid", "u-3"}, {"type", "audio"}, {"displayName", "Bows"}, {"duration", 7.0}}})}},
        {}};
    api.answers["GET /api/state/summary"] = {
        200,
        json{{"project", {{"name", "Show"}, {"hasOpenProject", true}, {"audioLoading", false}}},
             {"selection", {{"itemUuid", "u-3"}}},
             {"next", {{"itemUuid", "u-2"}, {"source", "override"}, {"name", "Rain"}, {"index", {1, 0}}}},
             {"playing", json::array({{{"itemUuid", "u-1"}, {"transport", "playing"}, {"triggerSeq", 4},
                                       {"elapsedSec", 5.25}, {"remainingSec", 14.75}, {"durationSec", 20.0}},
                                      {{"itemUuid", "u-3"}, {"transport", "paused"}, {"triggerSeq", 9},
                                       {"elapsedSec", 1.0}, {"remainingSec", 6.0}, {"durationSec", 7.0}}})},
             {"cart", json::array({{{"slot", 0}, {"page", 0}, {"cart", 0}, {"itemUuid", "c-1"}, {"type", "audio"},
                                    {"name", "Sting"}, {"color", "#00ff00"}, {"playing", false}},
                                   {{"slot", 64}, {"page", 1}, {"cart", 0}, {"itemUuid", "tab:t-1"}, {"type", "tab"},
                                    {"name", "Songs"}, {"color", "#0000ff"}, {"playing", true}}})},
             {"server", {{"version", "2.7.0"}, {"masterChannels", 2}}}},
        {}};
    api.answers["GET /api/project/tabs"] = {
        200, json{{"cartPages", json::array({{{"slotBase", 0}, {"size", 2}}, {{"slotBase", 64}, {"size", 1}}})},
                  {"limits", {{"defaultCartsPerPage", 16}}}},
        {}};
    api.answers["GET /api/buses"] = {
        200,
        json::array({{{"id", "b-7"}, {"number", 7}, {"order", 2}, {"name", "FX"}, {"gainDb", -12.0}, {"mute", true},
                      {"pfl", false}, {"pan", 0.25}, {"output", {{"type", "bus"}, {"target", "b-master"}}},
                      {"sends", json::array({{{"id", "b-prev"}, {"levelDb", 0.0}, {"tap", "pre"}}})},
                      {"dsp", {{"eqEnabled", true}, {"gate", {{"on", false}, {"threshold", -40.0}}},
                               {"eq", json::array({{{"on", true}, {"type", "bell"}, {"freq", 1000.0}}})}}}},
                     {{"id", "b-master"}, {"number", 1}, {"order", 0}, {"master", true}, {"name", "Main"},
                      {"gainDb", 0.0}, {"output", {{"type", "output"}, {"target", "Main"}}}, {"sends", json::array()},
                      {"dsp", {{"eq", json::array()}}}},
                     {{"id", "b-prev"}, {"number", nullptr}, {"order", 1}, {"preview", true}, {"monoCheck", true},
                      {"name", "Preview"}, {"gainDb", -6.0}, {"sends", json::array()}, {"dsp", {{"eq", json::array()}}}}}),
        {}};
    api.answers["GET /api/selection"]          = {200, json{{"itemUuid", "u-3"}}, {}};
    api.answers["GET /api/ui/showmode"]        = {200, json{{"enabled", true}}, {}};
    api.answers["GET /api/ui/locale"]          = {200, json{{"locale", "en"}}, {}};
    api.answers["GET /api/master/gain"]        = {200, json{{"db", -6.0}}, {}};
    api.answers["GET /api/master/limiter"]     = {200, json{{"enabled", false}}, {}};
    api.answers["GET /api/master/channels/1/gain"] = {200, json{{"channel", 1}, {"db", -3.5}}, {}};
    api.answers["GET /api/preview"]            = {200, json{{"active", true}, {"itemUuid", "u-2"}}, {}};
    api.answers["GET /api/project/progress"]   = {200, json{{"loading", true}, {"loaded", 3}, {"total", 4}}, {}};
    api.answers["GET /api/health"]             = {200, json{{"ok", true}, {"name", "liveplay-server"}}, {}};
    api.answers["PATCH /api/project/settings"] = {200, json{{"autoSave", false}, {"stopAllFadeMs", 60000}}, {}};
}

struct Rig {
    FakeApi api;
    const AddressMap& map = AddressMap::embedded();
    HandlerTable table = handler_table();
    Who who{1, Transport::tcp, Role::read, "", "test client", false, "192.168.1.20", false};

    Rig() { fake_show(api); }

    // One literal address through its handler, as the dispatcher would run it.
    Outcome run(const std::string& address, std::vector<Arg> args = {}, Target* pattern = nullptr) {
        const auto match = map.find(address);
        if (!match) return Outcome::error("the map has no " + address);
        const Address& a = *match->address;
        const Message m{address, args};
        Show show{api};
        ClientApi client{api, who.token};
        const Target t = pattern ? *pattern : literal_target(*match);
        const Parsed none;
        const Call c{map, who, a, m, none, t, client, show};
        return table.at(a.handler)(c);
    }
    // The value a leaf answers, as text: "f:-6", "i:1", "s:Intro", "N"; or
    // the error.
    std::string read(const std::string& address, std::vector<Arg> args = {}) {
        const Outcome o = run(address, std::move(args));
        if (!o.good()) return (o.absent ? "absent: " : "error: ") + o.message;
        if (!o.answer || o.answer->args.size() != 1) return "no answer";
        if (o.answer->address != address) return "answered on " + o.answer->address;
        const Arg& v = o.answer->args.front();
        switch (v.type) {
            case 'f': return std::format("f:{}", std::round(v.f * 10000.0f) / 10000.0f);
            case 'i': return std::format("i:{}", v.i);
            case 's': return "s:" + v.s;
            case 'N': return "N";
            default: return std::format("type {}", v.type);
        }
    }
};

static Arg s(const char* v) { return Arg::string(v); }
static Arg f(float v) { return Arg::real(v); }
static Arg i(int v) { return Arg::integer(v); }

int main() {
    // ---- Values -------------------------------------------------------------------
    check("a cue number counts from the show's start", cue_number({1, 34}, 1) == "2.35" && cue_number({0}, 0) == "0" &&
                                                         cue_number({}, 1).empty());
    check("the trimmed length: out less in", close_to(trimmed_length(30, 2, 22), 20));
    check("...the file's end without an out point", close_to(trimmed_length(30, 2, 0), 28));
    check("...an out point before the in point is none", close_to(trimmed_length(30, 10, 5), 20));
    check("...never less than nothing, nor a NaN", close_to(trimmed_length(1, 5, 0), 0) && close_to(trimmed_length(NAN, 0, 0), 0));
    check("time text is MM:SS.t, floored", elapsed_text(83.47) == "01:23.4" && elapsed_text(0) == "00:00.0" &&
                                               elapsed_text(83.4) == "01:23.4", elapsed_text(83.4));
    check("...up to 59:59.9, then h:mm:ss", elapsed_text(3599.95) == "59:59.9" && elapsed_text(3600) == "1:00:00" &&
                                                elapsed_text(3725.9) == "1:02:05");
    check("...remaining has its minus sign", remaining_text(14.75) == "-00:14.7");
    check("...and nothing odd is negative", elapsed_text(-3) == "00:00.0" && elapsed_text(NAN) == "00:00.0");
    check("volume: linear to dB as the server reads it", close_to(volume_db(1), 0) && close_to(volume_db(0.5), -6.0206) &&
                                                             close_to(volume_db(0.0001), -120) && close_to(volume_db(0), -120));
    check("...and back", close_to(db_to_volume(0), 1) && close_to(db_to_volume(-6.0206), 0.5));
    check("the fader is the desktop's travel, -60 to +12 dB", close_to(fader_position(-60), 0) && close_to(fader_position(12), 1) &&
                                                                  close_to(fader_position(0), 60.0 / 72) &&
                                                                  close_to(fader_position(-120), 0) && close_to(fader_position(40), 1));

    // ---- current and next, against summaries ----------------------------------------
    {
        const json fired = {{"playing", json::array({{{"itemUuid", "a"}, {"transport", "fading_in"}, {"triggerSeq", 2}},
                                                     {{"itemUuid", "b"}, {"transport", "playing"}, {"triggerSeq", 7}}})}};
        check("current is the cue fired last", current_cue(fired) == "b");
        const json paused = {{"playing", json::array({{{"itemUuid", "a"}, {"transport", "fading_out"}, {"triggerSeq", 2}},
                                                      {{"itemUuid", "b"}, {"transport", "paused"}, {"triggerSeq", 1}}})}};
        check("...a fading-out cue isn't current, a paused one is", current_cue(paused) == "b");
        check("...none when nothing plays", current_cue(json{{"playing", json::array()}}).empty() &&
                                                current_cue(json::object()).empty());
        Rig r;
        check("next is the summary's Up Next", r.read("/liveplay/next/id") == "s:u-2" &&
                                                   r.read("/liveplay/next/name") == "s:Rain" &&
                                                   r.read("/liveplay/next/source") == "s:override");
        check("...numbered from its index as the operator reads it", r.read("/liveplay/next/number") == "s:2.1",
              r.read("/liveplay/next/number"));
        r.api.answers["GET /api/state/summary"].body["next"] = {{"itemUuid", "u-3"}, {"source", "auto"}, {"index", {2}}};
        check("...derived (auto) as the summary derives it", r.read("/liveplay/next/source") == "s:auto" &&
                                                                 r.read("/liveplay/next/number") == "s:3");
        r.api.answers["GET /api/state/summary"].body["next"] = nullptr;
        check("...and empty when nothing is up next", r.read("/liveplay/next/id") == "s:" &&
                                                          r.read("/liveplay/next/number") == "s:" &&
                                                          r.read("/liveplay/next/source") == "s:");
    }

    // ---- The state model's frames ---------------------------------------------------
    {
        FakeApi api;
        fake_show(api);
        State st{api, false};
        std::vector<Message> sent;
        st.set_sink([&](const Message& m) { sent.push_back(m); });
        std::string why;
        const auto d1 = st.document(why);
        check("the document is read: the playlist, its groups and the cart-only items",
              d1 && d1->cues.size() == 4 && d1->cart_only.size() == 1 && d1->display_start == 1, why);
        check("...items found by uuid, cart-only too", d1 && d1->find("u-2") && d1->find("u-2")->index == std::vector<int>{1, 0} &&
                                                           d1->find("c-1") && d1->find("c-1")->cart_only && !d1->find("zz"));
        check("...volume defaults to unity", d1 && d1->find("u-3")->volume == 1.0 && d1->find("u-1")->volume == 0.5);
        const auto d2 = st.document(why);
        check("...and kept while nothing changes", d2 == d1 && api.count("GET", "/api/project/header") == 1);
        {
            // A change no frame tells of (a save carrying the desktop's
            // document): the document is read again once it is old.
            FakeApi aging;
            fake_show(aging);
            State young{aging, false, std::chrono::milliseconds{100}};
            const auto a1 = young.document(why);
            const auto a2 = young.document(why);
            std::this_thread::sleep_for(std::chrono::milliseconds{150});
            const auto a3 = young.document(why);
            check("...until it is old: then it is read again", a1 && a2 == a1 && a3 && a3 != a1 &&
                                                               aging.count("GET", "/api/project/header") == 2);
        }
        check("...after 5 s in the plugin", State::kMaxAge == std::chrono::seconds{5});

        st.deliver(R"({"op":"selection_changed","itemUuid":"u-1","type":"doc_patch"})");
        st.deliver(R"({"items":[],"type":"meters"})");
        check("a change the document doesn't hold leaves it be", st.document(why) == d1 &&
                                                                     api.count("GET", "/api/project/header") == 1);
        check("...a meters frame isn't queued, the other is applied", st.stats().frames == 1);
        check("...and the other is passed on as /liveplay/notify/<op>, the frame less its type",
              sent.size() == 1 && sent[0].address == "/liveplay/notify/selection_changed" &&
                  sent[0].args.size() == 1 && sent[0].args[0].s == R"({"itemUuid":"u-1","op":"selection_changed"})",
              sent.empty() ? "" : sent[0].args[0].s);

        st.deliver(R"({"op":"item_updated","patch":{"displayName":"X"},"type":"doc_patch","uuid":"u-1"})");
        const auto d3 = st.document(why);
        check("an item's change reads the document again", d3 && d3 != d1 && api.count("GET", "/api/project/header") == 2);
        st.deliver(R"({"op":"settings_patched","settings":{},"type":"doc_patch"})");
        st.document(why);
        st.deliver(R"({"type":"playback_snapshot","playing":[]})");
        st.document(why);
        check("...so do the settings, and a playback_snapshot (the session's first)",
              api.count("GET", "/api/project/header") == 4);

        sent.clear();
        st.deliver(R"({"op":"item_added","type":"doc_patch"})");
        st.deliver(R"({"op":"items_reordered","type":"doc_patch"})");
        st.deliver(R"({"op":"item_removed","type":"doc_patch"})");
        st.deliver(R"({"op":"item_updated","type":"doc_patch"})");
        st.deliver(R"({"op":"tabs_changed","type":"doc_patch"})");
        st.deliver(R"({"op":"meter_hz_changed","hz":5,"type":"doc_patch"})");
        st.sync();
        std::vector<std::string> addrs;
        for (const auto& m : sent) addrs.push_back(m.address);
        // An item updated keeps its address: its own leaves say what changed.
        check("the playlist's and the tabs' changes are said so; a connection's own isn't passed on",
              addrs == std::vector<std::string>{"/liveplay/notify/item_added", "/liveplay/cuelist/changed",
                                                "/liveplay/notify/items_reordered", "/liveplay/cuelist/changed",
                                                "/liveplay/notify/item_removed", "/liveplay/cuelist/changed",
                                                "/liveplay/notify/item_updated", "/liveplay/notify/tabs_changed",
                                                "/liveplay/tabs/changed"});

        st.deliver("{not json");
        st.deliver("[1,2]");
        st.sync();
        check("a frame that isn't an object is counted, and nothing else happens", st.stats().malformed == 2);

        check("no wait until advance_pending says so", !st.advance().pending);
        st.deliver(R"({"dueInMs":2500,"fromUuid":"u-1","op":"advance_pending","type":"doc_patch"})");
        const Advance a = st.advance();
        const double left = std::chrono::duration<double>(a.due - StateClock::now()).count();
        check("advance_pending: pending, from which cue, due when", a.pending && a.from_uuid == "u-1" && left > 2.0 &&
                                                                       left <= 2.5,
              std::to_string(left));
        st.deliver(R"({"dueInMs":0,"fromUuid":"","op":"advance_pending","type":"doc_patch"})");
        check("...and an empty fromUuid is none", !st.advance().pending);
        st.deliver(R"({"dueInMs":900,"fromUuid":"u-1","op":"advance_pending","type":"doc_patch"})");
        st.deliver(R"({"op":"project_changed","type":"doc_patch"})");
        check("...which a show loading ends", !st.advance().pending);

        const auto reads = api.count("GET", "/api/project/header");
        for (std::size_t k = 0; k <= State::kMaxQueued; ++k) st.deliver(R"({"op":"selection_changed","type":"doc_patch"})");
        st.document(why);
        check("past kMaxQueued frames, everything is read again", st.stats().overflows == 1 &&
                                                                  api.count("GET", "/api/project/header") == reads + 1);
        check("...and the frames that overflowed aren't applied", st.stats().frames < 100,
              std::to_string(st.stats().frames));

        // The thread applies what comes without a read asking.
        std::atomic<int> passed{0};
        st.set_sink([&](const Message&) { ++passed; });
        st.start();
        st.deliver(R"({"op":"locale_changed","locale":"fr","type":"doc_patch"})");
        for (int k = 0; k < 400 && passed == 0; ++k) std::this_thread::sleep_for(std::chrono::milliseconds{5});
        check("with the thread running, a frame is passed on by itself", passed == 1);
        st.stop();

        FakeApi down;
        down.answers["GET /api/project/header"] = {0, nullptr, "timed out"};
        State gone{down, false};
        check("a document that can't be read says why", !gone.document(why) && has(why, "didn't answer"), why);
    }

    // ---- Cue leaves -----------------------------------------------------------------
    {
        Rig r;
        check("a cue's name and colour", r.read("/liveplay/cue/1/name") == "s:Intro" &&
                                             r.read("/liveplay/cue/1/color") == "s:#ff0000");
        check("...by uuid too", r.read("/liveplay/cue_id/u-2/name") == "s:Rain");
        check("its volume, in dB", r.read("/liveplay/cue/1/volume") == "f:-6.0206" &&
                                       r.read("/liveplay/cue/3/volume") == "f:0", r.read("/liveplay/cue/1/volume"));
        check("transport and its 0/1 leaves", r.read("/liveplay/cue/1/transport") == "s:playing" &&
                                                  r.read("/liveplay/cue/1/playing") == "i:1" &&
                                                  r.read("/liveplay/cue/1/paused") == "i:0" &&
                                                  r.read("/liveplay/cue/3/transport") == "s:paused" &&
                                                  r.read("/liveplay/cue/3/playing") == "i:0" &&
                                                  r.read("/liveplay/cue/3/paused") == "i:1" &&
                                                  r.read("/liveplay/cue/2.1/transport") == "s:stopped");
        check("time on air is the summary's", r.read("/liveplay/cue/1/elapsed") == "f:5.25" &&
                                                  r.read("/liveplay/cue/1/remaining") == "f:14.75" &&
                                                  r.read("/liveplay/cue/1/duration") == "f:20" &&
                                                  r.read("/liveplay/cue/1/progress") == "f:0.2625");
        check("...as text too", r.read("/liveplay/cue/1/elapsed/text") == "s:00:05.2" &&
                                    r.read("/liveplay/cue/1/remaining/text") == "s:-00:14.7");
        check("a stopped cue has played none of its trimmed length", r.read("/liveplay/cue/2.1/elapsed") == "f:0" &&
                                                                         r.read("/liveplay/cue/2.1/remaining") == "f:12.5" &&
                                                                         r.read("/liveplay/cue/2.1/duration") == "f:12.5" &&
                                                                         r.read("/liveplay/cue/2.1/progress") == "f:0");
        check("armed is the override; selected is the selection", r.read("/liveplay/cue/2.1/armed") == "i:1" &&
                                                                      r.read("/liveplay/cue/1/armed") == "i:0" &&
                                                                      r.read("/liveplay/cue/3/selected") == "i:1" &&
                                                                      r.read("/liveplay/cue/1/selected") == "i:0");
        {
            Rig derived;
            derived.api.answers["GET /api/state/summary"].body["next"] = {{"itemUuid", "u-2"}, {"source", "auto"},
                                                                         {"index", {1, 0}}};
            check("...not the cue Up Next works out by itself", derived.read("/liveplay/cue/2.1/armed") == "i:0" &&
                                                                    derived.read("/liveplay/next/id") == "s:u-2");
        }
        {
            Rig stopped;
            stopped.api.answers["GET /api/state/summary"].body["playing"] = json::array();
            check("a stopped cue's length is in point to out point, not the whole file (30 s, trimmed 2 to 22)",
                  stopped.read("/liveplay/cue/1/remaining") == "f:20" && stopped.read("/liveplay/cue/1/duration") == "f:20" &&
                      stopped.read("/liveplay/cue/1/remaining/text") == "s:-00:20.0" &&
                      stopped.read("/liveplay/cue/1/elapsed") == "f:0",
                  stopped.read("/liveplay/cue/1/remaining"));
        }
        check("number, id and type", r.read("/liveplay/cue/2.1/number") == "s:2.1" &&
                                         r.read("/liveplay/cue_id/u-2/number") == "s:2.1" &&
                                         r.read("/liveplay/cue/2/type") == "s:group" &&
                                         r.read("/liveplay/cue/selected/id") == "s:u-3");
        check("a cart-only cue by uuid has no number", r.read("/liveplay/cue_id/c-1/number") == "s:");
        check("a cue the show hasn't is an error", has(r.read("/liveplay/cue/9/name"), "no cue 9") &&
                                                       has(r.read("/liveplay/cue_id/zz/name"), "no cue zz"));

        r.api.requests.clear();
        const auto w = r.run("/liveplay/cue/1/name", {s("Overture")});
        check("a name is written to the item, then read again",
              w.good() && r.api.last_write() == R"(PATCH /api/project/items/u-1 {"displayName":"Overture"})" &&
                  w.answer && w.answer->address == "/liveplay/cue/1/name" &&
                  r.api.count("GET", "/api/project/header") == 2,
              r.api.last_write());
        r.run("/liveplay/cue/1/volume", {f(0.0f)});
        check("a volume is written linear", has(r.api.last_write(), R"("volume":1.0)"), r.api.last_write());
        r.run("/liveplay/cue/1/volume", {i(40)});
        check("...no louder than the desktop's +6 dB", has(r.api.last_write(), R"("volume":2.0)"), r.api.last_write());
        check("a name takes a string", has(r.read("/liveplay/cue/1/name", {i(3)}), "takes a string"));
        check("a read-only leaf says so", has(r.read("/liveplay/cue/1/transport", {s("playing")}), "is read-only"));
        check("one value at most", has(r.read("/liveplay/cue/1/name", {s("a"), s("b")}), "takes no argument"));
    }

    // ---- Cart leaves ----------------------------------------------------------------
    {
        Rig r;
        check("a cart reads its cue: name, type, id, volume, length", r.read("/liveplay/cart/1.1/name") == "s:Sting" &&
                                                                       r.read("/liveplay/cart/1.1/type") == "s:audio" &&
                                                                       r.read("/liveplay/cart/slot/0/id") == "s:c-1" &&
                                                                       r.read("/liveplay/cart/page/1/1/volume") == "f:0" &&
                                                                       r.read("/liveplay/cart/1.1/duration") == "f:4");
        check("...stopped, with its whole length to come", r.read("/liveplay/cart/1.1/transport") == "s:stopped" &&
                                                               r.read("/liveplay/cart/1.1/remaining") == "f:4");
        check("an empty cart reads empty and stopped", r.read("/liveplay/cart/1.2/name") == "s:" &&
                                                           r.read("/liveplay/cart/1.2/id") == "s:" &&
                                                           r.read("/liveplay/cart/1.2/type") == "s:" &&
                                                           r.read("/liveplay/cart/1.2/playing") == "i:0");
        check("...and has no volume, length or time", has(r.read("/liveplay/cart/1.2/volume"), "absent: cart 1.2 is empty") &&
                                                          has(r.read("/liveplay/cart/1.2/duration"), "absent") &&
                                                          has(r.read("/liveplay/cart/1.2/elapsed"), "absent"));
        check("a tab's cart: its name, type tab, playing with the tab",
              r.read("/liveplay/cart/2.1/name") == "s:Songs" && r.read("/liveplay/cart/2.1/type") == "s:tab" &&
                  r.read("/liveplay/cart/2.1/playing") == "i:1" && r.read("/liveplay/cart/2.1/transport") == "s:playing" &&
                  has(r.read("/liveplay/cart/2.1/volume"), "absent: cart 2.1 plays a whole playlist tab"));
        check("a cart past the page's end is an error", has(r.read("/liveplay/cart/1.3/name"), "has 2 carts"));
        r.run("/liveplay/cart/1.1/color", {s("#123456")});
        check("a cart's colour is its cue's", r.api.last_write() == R"(PATCH /api/project/items/c-1 {"color":"#123456"})",
              r.api.last_write());
        check("...and an empty cart's can't be written", has(r.read("/liveplay/cart/1.2/name", {s("x")}), "is empty"));
    }

    // ---- Bus leaves -----------------------------------------------------------------
    {
        Rig r;
        check("a bus's fields by number, role or id", r.read("/liveplay/bus/7/name") == "s:FX" &&
                                                         r.read("/liveplay/bus/master/name") == "s:Main" &&
                                                         r.read("/liveplay/bus_id/b-7/number") == "i:7" &&
                                                         r.read("/liveplay/bus/preview/number") == "N");
        check("gain in dB and as a fader", r.read("/liveplay/bus/7/gain") == "f:-12" &&
                                               r.read("/liveplay/bus/7/fader") == "f:0.6667",
              r.read("/liveplay/bus/7/fader"));
        check("mute, pfl, pan, output", r.read("/liveplay/bus/7/mute") == "i:1" && r.read("/liveplay/bus/7/pfl") == "i:0" &&
                                            r.read("/liveplay/bus/7/pan") == "f:0.25" &&
                                            r.read("/liveplay/bus/7/output/type") == "s:bus" &&
                                            r.read("/liveplay/bus/7/output/target") == "s:b-master");
        check("a send by its destination", r.read("/liveplay/bus/7/send/preview/tap") == "s:pre" &&
                                               r.read("/liveplay/bus/7/send/preview/level") == "f:0" &&
                                               r.read("/liveplay/bus/7/send/preview/fader") == "f:0.8333");
        check("...a send it hasn't is nothing to read", has(r.read("/liveplay/bus/7/send/1/tap"), "absent: bus 7 doesn't send to bus 1"));
        check("DSP, band 1 is eq[0]", r.read("/liveplay/bus/7/dsp/eq/enabled") == "i:1" &&
                                          r.read("/liveplay/bus/7/dsp/eq/1/type") == "s:bell" &&
                                          r.read("/liveplay/bus/7/dsp/eq/1/freq") == "f:1000" &&
                                          r.read("/liveplay/bus/7/dsp/gate/threshold") == "f:-40");
        check("...a band past the last is nothing to read", has(r.read("/liveplay/bus/7/dsp/eq/2/on"), "absent: bus 7 has 1 EQ band"));
        check("a bus that isn't there", has(r.read("/liveplay/bus/9/name"), "no bus 9"));

        r.run("/liveplay/bus/7/name", {s("Reverb")});
        check("a name is PATCHed", r.api.last_write() == R"(PATCH /api/buses/b-7 {"name":"Reverb"})", r.api.last_write());
        r.run("/liveplay/bus/7/number", {f(12.0f)});
        check("a number as a whole number", r.api.last_write() == R"(PATCH /api/buses/b-7 {"number":12})", r.api.last_write());
        check("...not a fraction", has(r.read("/liveplay/bus/7/number", {f(1.5f)}), "whole number"));
        r.run("/liveplay/bus/7/mute", {s("off")});
        check("mute takes off", r.api.last_write() == R"(PATCH /api/buses/b-7 {"mute":false})", r.api.last_write());
        r.run("/liveplay/bus/7/pfl", {i(1)});
        check("pfl through its route", r.api.last_write() == R"(POST /api/buses/b-7/pfl {"pfl":true})", r.api.last_write());
        r.run("/liveplay/bus/7/output/type", {s("output")});
        check("a new output type goes to its own target: the output the master bus plays to",
              r.api.last_write() == R"(PATCH /api/buses/b-7 {"output":{"target":"Main","type":"output"}})",
              r.api.last_write());
        r.run("/liveplay/bus/7/output/type", {s("none")});
        check("...none to none, sent without a target",
              r.api.last_write() == R"(PATCH /api/buses/b-7 {"output":{"type":"none"}})",
              r.api.last_write());
        r.run("/liveplay/bus/7/output/type", {s("bus")});
        check("...the type it has keeps its target",
              r.api.last_write() == R"(PATCH /api/buses/b-7 {"output":{"target":"b-master","type":"bus"}})",
              r.api.last_write());
        r.run("/liveplay/bus/7/output/target", {s("b-prev")});
        check("a target keeps the type", r.api.last_write() == R"(PATCH /api/buses/b-7 {"output":{"target":"b-prev","type":"bus"}})",
              r.api.last_write());
        check("...an output type is one the API has", has(r.read("/liveplay/bus/7/output/type", {s("master")}), "isn't one of"));
        {
            Rig n;
            n.api.answers["GET /api/buses"].body[0]["output"] = json{{"type", "none"}, {"target", ""}};
            const auto writes = n.api.requests.size();
            check("a bus that goes to no output takes a type before a target",
                  has(n.read("/liveplay/bus/7/output/target", {s("b-master")}), "write its output/type") &&
                      std::none_of(n.api.requests.begin() + static_cast<std::ptrdiff_t>(writes), n.api.requests.end(),
                                   [](const FakeApi::Req& q) { return q.method != "GET"; }));
            n.run("/liveplay/bus/7/output/type", {s("bus")});
            check("...and a type routes it to the master bus",
                  n.api.last_write() == R"(PATCH /api/buses/b-7 {"output":{"target":"b-master","type":"bus"}})",
                  n.api.last_write());
        }
        {
            // The bus renumbered: the answer is the bus the write reached.
            Rig n;
            n.api.after_write = [](FakeApi& api, const FakeApi::Req& q) {
                if (q.path == "/api/buses/b-7" && q.body && q.body->contains("number"))
                    api.answers["GET /api/buses"].body[0]["number"] = (*q.body)["number"];
            };
            check("a renumbered bus answers its new number on the address it was written at",
                  n.read("/liveplay/bus/7/number", {i(12)}) == "i:12", n.read("/liveplay/bus/12/number"));
        }
        r.run("/liveplay/bus/7/send/preview/tap", {s("post")});
        check("a send's tap: the whole list, that one changed",
              r.api.last_write() == R"(PATCH /api/buses/b-7 {"sends":[{"id":"b-prev","levelDb":0.0,"tap":"post"}]})",
              r.api.last_write());
        r.run("/liveplay/bus/7/dsp/gate/on", {i(1)});
        check("a DSP switch: the part of the object that holds it",
              r.api.last_write() == R"(PATCH /api/buses/b-7 {"dsp":{"gate":{"on":true}}})", r.api.last_write());
        r.run("/liveplay/bus/7/dsp/eq/enabled", {i(0)});
        check("...at the top too", r.api.last_write() == R"(PATCH /api/buses/b-7 {"dsp":{"eqEnabled":false}})",
              r.api.last_write());
        r.run("/liveplay/bus/7/dsp/eq/2/type", {s("notch")});
        check("an EQ band: a list reaching it, the bands before it left be",
              r.api.last_write() == R"(PATCH /api/buses/b-7 {"dsp":{"eq":[{},{"type":"notch"}]}})", r.api.last_write());
        check("...but not past the next one", has(r.read("/liveplay/bus/7/dsp/eq/4/on", {i(1)}), "the next one it can have is band 2"));
        check("a continuous leaf is WP9's to write", has(r.read("/liveplay/bus/7/gain", {f(-3)}), "WP9") &&
                                                         has(r.read("/liveplay/bus/7/dsp/eq/1/freq", {f(200)}), "WP9") &&
                                                         has(r.read("/liveplay/master/fader", {f(0.5f)}), "WP9"));
    }

    // ---- Master, Preview, project, the rest ------------------------------------------
    {
        Rig r;
        check("master gain, fader, limiter", r.read("/liveplay/master/gain") == "f:-6" &&
                                                 r.read("/liveplay/master/fader") == "f:0.75" &&
                                                 r.read("/liveplay/master/limiter") == "i:0");
        check("output 2's trim is the API's channel 1", r.read("/liveplay/master/channel/2/trim") == "f:-3.5");
        check("...and there is no output 3 on two", has(r.read("/liveplay/master/channel/3/trim"), "2 master outputs"));
        r.run("/liveplay/master/channel/2/trim", {f(-1.5f)});
        check("...written to its route", r.api.last_write() == R"(POST /api/master/channels/1/gain {"db":-1.5})",
              r.api.last_write());
        r.run("/liveplay/master/limiter", {s("on")});
        check("the limiter set, not toggled", r.api.last_write() == R"(POST /api/master/limiter {"enabled":true})");
        check("Preview: active, id, number, mono", r.read("/liveplay/preview/active") == "i:1" &&
                                                       r.read("/liveplay/preview/id") == "s:u-2" &&
                                                       r.read("/liveplay/preview/number") == "s:2.1" &&
                                                       r.read("/liveplay/preview/mono") == "i:1");
        r.run("/liveplay/preview/mono", {i(0)});
        check("...mono set", r.api.last_write() == R"(POST /api/preview/mono {"mono":false})");
        check("project: name, open, loading, version", r.read("/liveplay/project/name") == "s:Show" &&
                                                           r.read("/liveplay/project/open") == "i:1" &&
                                                           r.read("/liveplay/project/loading") == "i:0" &&
                                                           r.read("/liveplay/project/version") == "s:2.7");
        check("...progress, loaded over total", r.read("/liveplay/project/progress") == "f:0.75");
        r.api.answers["GET /api/project/progress"].body = {{"loading", false}, {"loaded", 0}, {"total", 0}};
        check("...1 when nothing is loading", r.read("/liveplay/project/progress") == "f:1");
        check("show mode, locale, selection", r.read("/liveplay/showmode") == "i:1" && r.read("/liveplay/locale") == "s:en" &&
                                                  r.read("/liveplay/selection/id") == "s:u-3" &&
                                                  r.read("/liveplay/selection/number") == "s:3" &&
                                                  r.read("/liveplay/selection/name") == "s:Bows");
        r.run("/liveplay/showmode", {s("false")});
        check("...show mode set, not toggled", r.api.last_write() == R"(POST /api/ui/showmode {"enabled":false})");
        check("no state model: no advance", r.read("/liveplay/advance/pending") == "i:0" &&
                                                r.read("/liveplay/advance/from") == "s:" &&
                                                r.read("/liveplay/advance/due") == "f:0");

        check("a setting as the header has it", r.read("/liveplay/project/setting/autoSave") == "i:1" &&
                                                    r.read("/liveplay/project/setting/stopAllFadeMs") == "i:1500" &&
                                                    r.read("/liveplay/project/setting/outputTargetLevels") ==
                                                        R"(s:{"lufs":-23})");
        check("...N when the show doesn't set it", r.read("/liveplay/project/setting/goContinuesFrom") == "N");
        check("...and only the ones osc.json names", has(r.read("/liveplay/project/setting/meterMode"), "settings table"));
        const auto w = r.run("/liveplay/project/setting/autoSave", {s("off")});
        check("a setting is written as its type", w.good() &&
                                                      r.api.last_write() == R"(PATCH /api/project/settings {"autoSave":false})",
              w.message);
        const auto clamp = r.run("/liveplay/project/setting/stopAllFadeMs", {i(90000)});
        check("...a number LivePlay clamps is taken", clamp.good(), clamp.message);
        const auto drop = r.run("/liveplay/project/setting/goContinuesFrom", {s("latest")});
        check("...a value LivePlay didn't store is an error", !drop.good() && has(drop.message, "didn't store goContinuesFrom"),
              drop.message);
        check("...an enum is one of its values", has(r.read("/liveplay/project/setting/goContinuesFrom", {s("first")}), "isn't one of"));
        check("...a computed one is read-only", has(r.read("/liveplay/project/setting/outputTargetLevels", {s("{}")}), "read-only"));
        check("...a bool takes a bool", has(r.read("/liveplay/project/setting/autoSave", {s("maybe")}), "takes 1 or 0"));
        r.run("/liveplay/project/setting/ltcOutput", {Arg::nil()});
        check("...and N clears a nullable one", r.api.last_write() == R"(PATCH /api/project/settings {"ltcOutput":null})",
              r.api.last_write());
    }

    // ---- Queries ----------------------------------------------------------------------
    {
        Rig r;
        const auto o = r.run("/liveplay/health");
        check("a query answers on /liveplay/reply/<address>", o.good() && o.answer &&
                                                                  o.answer->address == "/liveplay/reply/health");
        const json h = o.answer ? json::parse(o.answer->args.front().s) : json{};
        check("...with the route's body as its data", h.value("status", "") == "ok" &&
                                                          h["data"] == json({{"ok", true}, {"name", "liveplay-server"}}));
        const auto list = r.run("/liveplay/cuelist");
        const json cl = list.answer ? json::parse(list.answer->args.front().s)["data"] : json{};
        check("the cuelist, flattened", cl.is_array() && cl.size() == 4 && cl[2]["number"] == "2.1" &&
                                            cl[2]["id"] == "u-2" && cl[0]["duration"] == 20.0 && cl[0]["name"] == "Intro",
              cl.dump());
        const auto who = r.run("/liveplay/whoami");
        const json wd = who.answer ? json::parse(who.answer->args.front().s)["data"] : json{};
        check("whoami is this client", wd == json({{"clientIp", "192.168.1.20"}, {"isLocal", false}, {"transport", "tcp"},
                                                   {"role", "read"}, {"connected", false}, {"login", false}}),
              wd.dump());
        check("a query takes no arguments", has(r.run("/liveplay/state", {i(1)}).message, "takes no arguments"));
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}

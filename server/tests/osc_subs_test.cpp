// ============================================================================
// osc_subs_test.cpp — standalone assertions for OSC subscriptions, broadcast
// destinations and the watcher (server/src/plugins/osc/subs.hpp, watch.hpp).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned (docs/osc/OSC_DEV_GUIDE.md §3.7; D-10, D-11, D-39):
//   * who a pattern reaches: `//` every value and the two changed messages,
//     never a meter or a notification; a notification only for a pattern
//     that starts /liveplay/notify/;
//   * a new subscription is sent what is known (the snapshot); a value is sent
//     once per change, as it is when sent; one LivePlay couldn't answer keeps
//     what was known; a complete reading forgets what has gone;
//   * events first, then state values at once, then time values at their
//     rate, never above the ceiling;
//   * the byte budget and what it banks; bundles of at most kBundleBytes;
//     T/F for bool leaves when asked; a UDP push too big for one datagram is
//     dropped and counted; at most kMaxEvents notifications wait;
//   * osc.maxPatternsPerClient; unsubscribe (one, all); forget and retain;
//   * destinations from the settings: defaults and refusals; a sink kept while
//     its settings are unchanged; a new one is sent its snapshot;
//   * a destination merged into a UDP client: each value once, the client's
//     options first, and sent for itself again when the merge ends;
//   * the watcher: the routes a frame makes stale; a pass reads the show and
//     offers it; a second reads nothing it has fresh; a time pass reads the
//     summary alone; the ceiling from meterBroadcastHz; a failed read keeps
//     what is known; its thread passes soon after a frame and ticks at the
//     time rate while a cue is on air.
// ============================================================================
#include "address_map.hpp"
#include "settings.hpp"
#include "shared.hpp"
#include "subs.hpp"
#include "watch.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>

using namespace liveplay::plugins::osc;
using namespace std::chrono_literals;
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

static Arg s(const std::string& v) { return Arg::string(v); }
static Arg f(float v) { return Arg::real(v); }
static Arg i(int v) { return Arg::integer(v); }

static const AddressMap& map() { return AddressMap::embedded(); }

static Reading val(std::string address, Arg v, ValueClass cls = ValueClass::state, bool boolean = false) {
    Reading r;
    r.address = std::move(address);
    r.cls     = cls;
    r.boolean = boolean;
    r.value   = std::move(v);
    return r;
}

static std::string text(const Arg& v) {
    switch (v.type) {
        case 'f': return std::format("f:{}", std::round(v.f * 10000.0f) / 10000.0f);
        case 'i': return std::format("i:{}", v.i);
        case 's': return "s:" + v.s;
        case 'T': return "T";
        case 'F': return "F";
        case 'N': return "N";
        default: return std::format("type {}", v.type);
    }
}

// Every message in what a take returned, bundles opened (each counted).
static std::vector<Message> opened(const std::vector<std::string>& packets, int* bundles = nullptr) {
    std::vector<Message> out;
    for (const auto& p : packets) {
        const auto d = liveplay::osc::decode(p.data(), p.size());
        if (!d) {
            out.push_back(Message{"<malformed>", {}});
            continue;
        }
        if (d->is_bundle && bundles) ++*bundles;
        liveplay::osc::for_each_message(*d, [&](const Message& m) { out.push_back(m); });
    }
    return out;
}
// The value sent on `address`, as text: "none" when it wasn't, "twice" when
// it was more than once.
static std::string value_of(const std::vector<Message>& ms, std::string_view address) {
    const Message* found = nullptr;
    int n = 0;
    for (const auto& m : ms)
        if (m.address == address) {
            found = &m;
            ++n;
        }
    if (n == 0) return "none";
    if (n > 1) return "twice";
    if (found->args.size() != 1) return std::format("{} args", found->args.size());
    return text(found->args.front());
}
static std::string addresses(const std::vector<Message>& ms) {
    std::string out;
    for (const auto& m : ms) out += (out.empty() ? "" : " ") + m.address;
    return out;
}
static std::size_t bytes_of(const std::vector<std::string>& packets) {
    std::size_t n = 0;
    for (const auto& p : packets) n += p.size();
    return n;
}

static SinkOptions tcp() {
    SinkOptions o;
    o.udp = false;
    return o;
}

// ---- A fake API with a fake show (as osc_state_test's) ----------------------------

class FakeApi final : public ApiClient {
public:
    struct Req {
        std::string method, path;
    };
    std::vector<Req> requests;
    std::map<std::string, ApiResponse> answers;   // "GET /api/state/summary"

    ApiResponse request(std::string_view method, std::string_view path, const json*, std::string_view,
                        std::optional<std::chrono::milliseconds>) override {
        std::lock_guard lk{mutex};
        requests.push_back({std::string{method}, std::string{path}});
        const auto it = answers.find(std::string{method} + " " + std::string{path});
        if (it != answers.end()) return it->second;
        if (method == "GET") return {404, json{{"error", "not found"}}, {}};
        return {200, json{{"ok", true}}, {}};
    }
    ApiResponse command(const json&, std::string_view) override { return {200, nullptr, {}}; }
    liveplay::plugins::FrameSubscription on_frame(std::function<void(std::string)>) override {
        return {nullptr, [](void*) {}};
    }
    bool auth_required() override { return false; }
    std::optional<bool> token_is_api(std::string_view) override { return true; }

    int count(const std::string& path) {
        std::lock_guard lk{mutex};
        int n = 0;
        for (const auto& r : requests) n += r.method == "GET" && r.path == path;
        return n;
    }
    void set(const std::string& key, ApiResponse r) {
        std::lock_guard lk{mutex};
        answers[key] = std::move(r);
    }
    json& summary() { return answers["GET /api/state/summary"].body; }

    std::mutex mutex;
};

// Cue numbers start at 1: 1 (u-1, playing), 2 (u-2), 3 (u-3, paused).
static void fake_show(FakeApi& api) {
    api.answers["GET /api/project/header"] = {
        200, json{{"version", "2.7"}, {"settings", {{"indexDisplayStart", 1}, {"autoSave", true}}},
                  {"cartOnlyItems", json::array()}},
        {}};
    api.answers["GET /api/project/items?offset=0&limit=1000"] = {
        200,
        json{{"total", 3},
             {"items", json::array({{{"uuid", "u-1"}, {"type", "audio"}, {"displayName", "Intro"}, {"duration", 30.0}},
                                    {{"uuid", "u-2"}, {"type", "audio"}, {"displayName", "Rain"}, {"duration", 12.5}},
                                    {{"uuid", "u-3"}, {"type", "audio"}, {"displayName", "Bows"}, {"duration", 7.0}}})}},
        {}};
    api.answers["GET /api/state/summary"] = {
        200,
        json{{"project", {{"name", "Show"}, {"hasOpenProject", true}, {"audioLoading", false}}},
             {"selection", {{"itemUuid", "u-3"}}},
             {"next", {{"itemUuid", "u-2"}, {"source", "auto"}, {"name", "Rain"}, {"index", {1}}}},
             {"playing", json::array({{{"itemUuid", "u-1"}, {"transport", "playing"}, {"triggerSeq", 4},
                                       {"elapsedSec", 5.25}, {"remainingSec", 24.75}, {"durationSec", 30.0}},
                                      {{"itemUuid", "u-3"}, {"transport", "paused"}, {"triggerSeq", 2},
                                       {"elapsedSec", 1.0}, {"remainingSec", 6.0}, {"durationSec", 7.0}}})},
             {"cart", json::array()},
             {"server", {{"version", "2.7.0"}, {"masterChannels", 2}, {"meterBroadcastHz", 20}}}},
        {}};
    api.answers["GET /api/project/tabs"] = {200, json{{"cartPages", json::array()}}, {}};
    api.answers["GET /api/selection"]    = {200, json{{"itemUuid", "u-3"}}, {}};
    api.answers["GET /api/ui/showmode"]  = {200, json{{"enabled", true}}, {}};
}

// The values a test table starts with.
static std::vector<Reading> basics() {
    return {val("/liveplay/showmode", i(1), ValueClass::state, true), val("/liveplay/project/name", s("Show")),
            val("/liveplay/version", s("2.7.0")), val("/liveplay/cue/1/elapsed", f(5.25f), ValueClass::time)};
}

int main() {
    const auto t0 = Clock::now();

    // ---- The map's classes -----------------------------------------------------------
    {
        const auto cls = [](const char* address) {
            const auto m = map().find(address);
            return m ? std::optional<ValueClass>{value_class(*m->address)} : std::nullopt;
        };
        check("a cue's elapsed is a time value, showmode a state one",
              cls("/liveplay/cue/1/elapsed") == ValueClass::time && cls("/liveplay/showmode") == ValueClass::state &&
                  cls("/liveplay/cart/1.1/remaining/text") == ValueClass::time);
    }

    // ---- Who a pattern reaches ---------------------------------------------------------
    {
        Subscriptions subs{map()};
        check("// reaches values", subs.reachable("//").empty());
        check("...a notification pattern reaches the notifications", subs.reachable("/liveplay/notify/*").empty());
        check("...the changed messages can be subscribed to", subs.reachable("/liveplay/cuelist/changed").empty() &&
                                                                  subs.reachable("/liveplay/tabs/changed").empty());
        check("...a reply address isn't something pushed", !subs.reachable("/liveplay/reply/x").empty());
        check("...nor an address the map hasn't", has(subs.reachable("/nothing/here"), "reaches nothing"),
              subs.reachable("/nothing/here"));
        check("...a malformed pattern says why", has(subs.reachable("/liveplay/[abc"), "can't match"),
              subs.reachable("/liveplay/[abc"));

        subs.subscribe(1, "//", std::nullopt);
        subs.subscribe(2, "/liveplay/notify/*", std::nullopt);
        subs.offer({val("/liveplay/meter/master/1/peak", f(-20), ValueClass::meter), val("/liveplay/showmode", i(1))},
                   false);
        check("// never reaches a meter", !subs.wanted("/liveplay/meter/master/1/peak", ValueClass::meter));
        subs.event(Message{"/liveplay/notify/item_added", {s("u-9")}});
        subs.event(Message{"/liveplay/cuelist/changed", {}});
        subs.event(Message{"/liveplay/cuelist/changed", {}});
        subs.event(Message{"/liveplay/tabs/changed", {}});
        const auto all = opened(subs.take(1, t0, {}));
        check("...// is sent the values and the changed messages, not meters or notifications",
              value_of(all, "/liveplay/showmode") == "i:1" && value_of(all, "/liveplay/tabs/changed") == "0 args" &&
                  value_of(all, "/liveplay/meter/master/1/peak") == "none" &&
                  value_of(all, "/liveplay/notify/item_added") == "none",
              addresses(all));
        check("...a changed message waiting twice is sent once", value_of(all, "/liveplay/cuelist/changed") == "0 args",
              addresses(all));
        check("...events go before values", !all.empty() && all.front().address == "/liveplay/cuelist/changed",
              addresses(all));
        const auto notes = opened(subs.take(2, t0, {}));
        check("a /liveplay/notify/ pattern is sent the notifications, and only what it names",
              value_of(notes, "/liveplay/notify/item_added") == "s:u-9" && notes.size() == 1, addresses(notes));
    }

    // ---- The snapshot, and each change once --------------------------------------------
    {
        Subscriptions subs{map()};
        subs.offer(basics(), true);
        const auto r = subs.subscribe(1, "/liveplay/showmode", std::nullopt);
        check("a new subscription is sent what is known", r.error.empty() && r.sent == 1 && !r.again &&
                                                              r.hz == kDefaultTimeHz,
              std::format("{} sent {}", r.error, r.sent));
        auto ms = opened(subs.take(1, t0, {}));
        check("...at the next flush", value_of(ms, "/liveplay/showmode") == "i:1" && ms.size() == 1, addresses(ms));
        check("...and nothing more while nothing changes", subs.take(1, t0 + 20ms, {}).empty());
        subs.offer({val("/liveplay/showmode", i(1), ValueClass::state, true)}, false);
        check("the same value read again isn't sent", subs.take(1, t0 + 40ms, {}).empty());
        for (const int v : {0, 1, 0}) subs.offer({val("/liveplay/showmode", i(v), ValueClass::state, true)}, false);
        ms = opened(subs.take(1, t0 + 60ms, {}));
        check("a value that changed three times between flushes is sent once, as it is now",
              value_of(ms, "/liveplay/showmode") == "i:0" && ms.size() == 1, addresses(ms));

        const auto again = subs.subscribe(1, "/liveplay/showmode", 5.0);
        check("subscribing again updates the rate and sends the snapshot again", again.again && again.hz == 5 &&
                                                                                    again.sent == 1);
        subs.take(1, t0 + 80ms, {});
        check("a bad rate is refused", !subs.subscribe(1, "//", 0.0).error.empty() &&
                                           !subs.subscribe(1, "//", -3.0).error.empty() &&
                                           !subs.subscribe(1, "//", std::numeric_limits<double>::quiet_NaN()).error.empty());
    }

    // ---- Unread, absent, forgotten ------------------------------------------------------
    {
        Subscriptions subs{map()};
        subs.subscribe(1, "//", std::nullopt);
        subs.offer({val("/liveplay/showmode", i(1)), val("/liveplay/project/name", s("Show"))}, true);
        subs.take(1, t0, {});
        Reading unread;
        unread.address = "/liveplay/project/name";
        unread.unread  = true;
        subs.offer({val("/liveplay/showmode", i(1)), unread}, true);
        check("a value LivePlay couldn't answer keeps what was known", subs.known() == 2 && subs.take(1, t0, {}).empty());
        subs.offer({val("/liveplay/showmode", i(1)), val("/liveplay/project/name", s("Show"))}, true);
        check("...so the same value read later isn't sent again", subs.take(1, t0, {}).empty());
        subs.offer({val("/liveplay/showmode", i(1))}, true);
        check("a complete reading forgets an address it no longer has", subs.known() == 1);
        subs.offer({val("/liveplay/showmode", i(0))}, false);
        Reading absent;
        absent.address = "/liveplay/showmode";
        subs.offer({absent}, true);
        check("a value waiting when it goes is not sent", subs.take(1, t0 + 20ms, {}).empty());
        check("...nor is it in a new subscription's snapshot", subs.subscribe(2, "//", std::nullopt).sent == 0);
        subs.offer({val("/liveplay/showmode", i(1))}, true);
        const auto ms = opened(subs.take(1, t0 + 40ms, {}));
        check("...and when it is back it is sent", value_of(ms, "/liveplay/showmode") == "i:1", addresses(ms));
    }

    // ---- Rates ----------------------------------------------------------------------
    {
        Subscriptions subs{map()};
        const auto r = subs.subscribe(1, "/liveplay/cue/*/elapsed", 10.0);
        subs.subscribe(2, "/liveplay/project/name", std::nullopt);
        check("a time subscription is at its rate", r.error.empty() && r.hz == 10 && subs.watched().time_hz == 10);
        int time_sent = 0, state_sent = 0;
        for (int k = 0; k < 150; ++k) {   // 3 s of flushes, every value changed at each
            subs.offer({val("/liveplay/cue/1/elapsed", f(static_cast<float>(k) * 0.02f), ValueClass::time),
                        val("/liveplay/project/name", s(std::format("n{}", k)))},
                       false);
            time_sent += static_cast<int>(opened(subs.take(1, t0 + k * 20ms, {})).size());
            state_sent += static_cast<int>(opened(subs.take(2, t0 + k * 20ms, {})).size());
        }
        check("a 10 Hz time value changing at every flush is sent 30 times in 3 s", time_sent == 30,
              std::format("{}", time_sent));
        check("...a state value at every flush it changed", state_sent == 150, std::format("{}", state_sent));

        subs.set_ceiling(5);
        const auto capped = subs.subscribe(3, "/liveplay/cue/*/remaining", 50.0);
        check("no rate goes above the ceiling (the server's meterHz)", capped.hz == 5 && subs.watched().time_hz == 5);
        Subscriptions only_state{map()};
        only_state.subscribe(1, "/liveplay/showmode", std::nullopt);
        check("...and no time rate is watched when nothing asks for a time value", only_state.watched().time_hz == 0);
    }

    // ---- The budget ---------------------------------------------------------------------
    {
        Subscriptions subs{map()};
        subs.set_limits(256, 4000);   // banks 1000 bytes
        subs.subscribe(1, "//", std::nullopt);
        std::vector<Reading> many;
        for (int k = 0; k < 200; ++k) many.push_back(val(std::format("/liveplay/cue/{:03}/name", k), s(std::format("n{:03}", k))));
        subs.offer(many, true);
        const std::size_t one = liveplay::osc::encode(Message{"/liveplay/cue/000/name", {s("n000")}}).size();
        std::vector<Message> got;
        std::size_t first = 0, by_one_second = 0;
        for (int k = 0; k <= 150; ++k) {   // 3 s
            const auto packets = subs.take(1, t0 + k * 20ms, {});
            if (k == 0) first = bytes_of(packets);
            if (k <= 50) by_one_second += bytes_of(packets);
            for (auto& m : opened(packets)) got.push_back(std::move(m));
        }
        check("a snapshot starts with the budget's bank (a quarter second)", first >= 1000 && first < 1000 + one,
              std::format("{} bytes", first));
        check("...then goes at the budget's pace", by_one_second <= 1000 + 4000 + one && by_one_second >= 4000,
              std::format("{} bytes in the first second", by_one_second));
        bool in_order = got.size() == 200;
        for (std::size_t k = 0; in_order && k < got.size(); ++k)
            in_order = got[k].address == std::format("/liveplay/cue/{:03}/name", k);
        check("...and everything arrives, in order", in_order, std::format("{} values", got.size()));
    }

    // ---- Bundles, booleans, too big --------------------------------------------------------
    {
        Subscriptions subs{map()};
        subs.subscribe(1, "//", std::nullopt);
        std::vector<Reading> many;
        for (int k = 0; k < 100; ++k) many.push_back(val(std::format("/liveplay/cue/{}/name", k), s("a name of some length")));
        subs.offer(many, true);
        SinkOptions bundles;
        bundles.bundles = true;
        const auto packets = subs.take(1, t0, bundles);
        int n = 0;
        const auto ms = opened(packets, &n);
        const bool small = std::all_of(packets.begin(), packets.end(), [](const std::string& p) { return p.size() <= kBundleBytes; });
        bool timetag = true;
        for (const auto& p : packets)
            if (const auto d = liveplay::osc::decode(p.data(), p.size())) timetag = timetag && d->is_bundle && d->time == 1;
        check("bundles carry every value, none over kBundleBytes, timetag 1 (now)",
              ms.size() == 100 && n == static_cast<int>(packets.size()) && n > 1 && small && timetag,
              std::format("{} values in {} packets", ms.size(), packets.size()));
        subs.offer({val("/liveplay/cue/0/name", s("another"))}, false);
        const auto single = subs.take(1, t0 + 20ms, bundles);
        int none = 0;
        opened(single, &none);
        check("...one message alone isn't bundled", single.size() == 1 && none == 0);

        Subscriptions bools{map()};
        bools.subscribe(1, "//", std::nullopt);
        bools.subscribe(2, "//", std::nullopt);
        bools.offer({val("/liveplay/showmode", i(1), ValueClass::state, true), val("/liveplay/project/loading", i(0), ValueClass::state, true),
                     val("/liveplay/cue/1/number", i(3))},
                    true);
        SinkOptions tf;
        tf.tf = true;
        const auto a = opened(bools.take(1, t0, tf));
        const auto b = opened(bools.take(2, t0, {}));
        check("a client that asked for T/F gets a bool leaf as T or F",
              value_of(a, "/liveplay/showmode") == "T" && value_of(a, "/liveplay/project/loading") == "F", addresses(a));
        check("...and every other int as it is", value_of(a, "/liveplay/cue/1/number") == "i:3");
        check("...one that didn't gets 1 and 0", value_of(b, "/liveplay/showmode") == "i:1" &&
                                                     value_of(b, "/liveplay/project/loading") == "i:0");

        Counters c;
        Subscriptions big{map(), &c};
        big.subscribe(1, "//", std::nullopt);
        big.subscribe(2, "//", std::nullopt);
        big.offer({val("/liveplay/project/name", s(std::string(9000, 'x')))}, true);
        check("a push too big for one datagram isn't sent over UDP, and is counted",
              big.take(1, t0, {}).empty() && c.push_dropped == 1);
        const auto over_tcp = big.take(2, t0, tcp());
        check("...over TCP it is", over_tcp.size() == 1 && over_tcp.front().size() > 9000 && c.pushed == 1);
    }

    // ---- The events cap -------------------------------------------------------------------
    {
        Counters c;
        Subscriptions subs{map(), &c};
        subs.subscribe(1, "/liveplay/notify/*", std::nullopt);
        for (int k = 0; k < 300; ++k) subs.event(Message{"/liveplay/notify/item_updated", {s(std::format("{}", k))}});
        const auto st = subs.status(1);
        check("at most kMaxEvents notifications wait, the oldest dropped and counted",
              st && st->waiting == kMaxEvents && c.events_dropped == 300 - kMaxEvents);
        const auto ms = opened(subs.take(1, t0, tcp()));
        check("...the newest are what is sent", ms.size() == kMaxEvents && !ms.empty() && text(ms.front().args.front()) == "s:44" &&
                                                    text(ms.back().args.front()) == "s:299");
    }

    // ---- Limits, unsubscribe, forget, retain ----------------------------------------------
    {
        Subscriptions subs{map()};
        subs.set_limits(2, 262144);
        check("subscriptions up to osc.maxPatternsPerClient", subs.subscribe(1, "/liveplay/showmode", std::nullopt).error.empty() &&
                                                                 subs.subscribe(1, "/liveplay/project/name", std::nullopt).error.empty());
        const auto third = subs.subscribe(1, "/liveplay/version", std::nullopt);
        check("...one more is refused, saying which setting", has(third.error, "maxPatternsPerClient"), third.error);
        check("...the same pattern again isn't one more", subs.subscribe(1, "/liveplay/showmode", std::nullopt).again &&
                                                              subs.patterns_of(1) == 2);
        subs.offer({val("/liveplay/showmode", i(1)), val("/liveplay/project/name", s("Show"))}, true);
        check("both wait", subs.status(1) && subs.status(1)->waiting == 2);
        check("unsubscribing one pattern", subs.unsubscribe(1, std::string_view{"/liveplay/project/name"}) == 1);
        const auto ms = opened(subs.take(1, t0, {}));
        check("...drops what waited for it alone", value_of(ms, "/liveplay/project/name") == "none" &&
                                                       value_of(ms, "/liveplay/showmode") == "i:1",
              addresses(ms));
        check("...a pattern it hasn't is nothing", subs.unsubscribe(1, std::string_view{"/nope"}) == 0);
        check("unsubscribing all: the client's sink goes", subs.unsubscribe(1, std::nullopt) == 1 && !subs.status(1));

        subs.subscribe(5, "//", std::nullopt);
        subs.subscribe(6, "//", std::nullopt);
        subs.set_destinations({DestinationSpec{"D", "127.0.0.1", 9001, true, {}}});
        subs.forget(5);
        check("forget: a client's subscriptions go", !subs.status(5) && subs.status(6));
        subs.retain({6});
        check("retain keeps the clients still here", subs.status(6).has_value());
        subs.retain({});
        const auto left = subs.sinks();
        check("...and drops the rest, never a destination", left.size() == 1 && is_destination(left.front()));
    }

    // ---- Destinations from the settings -----------------------------------------------------
    {
        const auto d = destinations_from(json::array(
            {{{"name", "Desk"}, {"host", "10.0.0.9"}, {"port", 9000}},
             {{"name", "Wall"}, {"host", "wall.local"}, {"port", 8000}, {"enabled", false}, {"patterns", {"/liveplay/showmode"}},
              {"timeHz", 20}, {"meterHz", 30}, {"booleans", "tf"}, {"bundles", true}}}));
        check("a destination's defaults: //, 4 Hz, meters 10 Hz, 1/0, no bundles, enabled",
              d.size() == 2 && d[0].patterns == std::vector<std::string>{"//"} && d[0].time_hz == 4 && d[0].meter_hz == 10 &&
                  !d[0].tf && !d[0].bundles && d[0].enabled);
        check("...and what the settings say", d[1].patterns == std::vector<std::string>{"/liveplay/showmode"} && d[1].time_hz == 20 &&
                                                  d[1].meter_hz == 30 && d[1].tf && d[1].bundles && !d[1].enabled);
        const auto refused = [](json entry) {
            try {
                destinations_from(json::array({entry}));
                return std::string{};
            } catch (const std::invalid_argument& e) {
                return std::string{e.what()};
            }
        };
        const json ok = {{"name", "Desk"}, {"host", "10.0.0.9"}, {"port", 9000}};
        auto no_port = ok, bad_port = ok, bad_bool = ok, no_host = ok, bad_patterns = ok;
        no_port.erase("port");
        bad_port["port"]         = "x";
        bad_bool["booleans"]     = "yes";
        no_host.erase("host");
        bad_patterns["patterns"] = "//";
        check("...one it can't read is refused, named",
              has(refused(no_port), "osc.destinations[0]") && !refused(bad_port).empty() && has(refused(bad_bool), "booleans") &&
                  !refused(no_host).empty() && has(refused(bad_patterns), "patterns"));
        bool not_list = false;
        try {
            destinations_from(json::object());
        } catch (const std::invalid_argument&) {
            not_list = true;
        }
        check("...as is a list that isn't one", not_list);
    }

    // ---- Destinations in the table ----------------------------------------------------------
    {
        Subscriptions subs{map()};
        subs.offer(basics(), true);
        const DestinationSpec a{"A", "127.0.0.1", 9001, true, {"//"}};
        const DestinationSpec b{"B", "127.0.0.1", 9002, true, {"/liveplay/showmode"}};
        const DestinationSpec off{"C", "127.0.0.1", 9003, false, {}};
        const auto ids = subs.set_destinations({a, b, off});
        check("the enabled destinations are sinks", ids.size() == 2 && is_destination(ids[0].first) &&
                                                         is_destination(ids[1].first) && ids[0].first != ids[1].first);
        const auto to_a = opened(subs.take(ids[0].first, t0, {}));
        const auto to_b = opened(subs.take(ids[1].first, t0, {}));
        check("...each is sent what it reaches at once", to_a.size() == 4 && value_of(to_b, "/liveplay/showmode") == "i:1" &&
                                                             to_b.size() == 1,
              addresses(to_a) + " | " + addresses(to_b));
        const auto same = subs.set_destinations({a, b});
        check("unchanged settings keep the sink, and nothing is sent again",
              same.size() == 2 && same[0].first == ids[0].first && same[1].first == ids[1].first &&
                  subs.take(ids[0].first, t0 + 20ms, {}).empty());
        DestinationSpec b2 = b;
        b2.patterns        = {"/liveplay/project/name"};
        const auto changed = subs.set_destinations({a, b2});
        check("a changed destination is a new sink, sent its snapshot",
              changed.size() == 2 && changed[0].first == ids[0].first && changed[1].first != ids[1].first &&
                  !subs.status(ids[1].first) &&
                  value_of(opened(subs.take(changed[1].first, t0, {})), "/liveplay/project/name") == "s:Show");
        DestinationSpec tf{"T", "127.0.0.1", 9004, true, {"/liveplay/showmode"}};
        tf.tf = true;
        const auto with_tf = subs.set_destinations({tf});
        check("...a destination's booleans: tf", with_tf.size() == 1 &&
                                                     value_of(opened(subs.take(with_tf[0].first, t0, {})), "/liveplay/showmode") == "T");
        subs.set_destinations({});
        check("removed destinations go", subs.sinks().empty());
    }

    // ---- Merged into a client -----------------------------------------------------------------
    {
        Subscriptions subs{map()};
        subs.offer(basics(), true);
        subs.subscribe(1, "/liveplay/showmode", std::nullopt);
        DestinationSpec d{"D", "127.0.0.1", 9001, true, {"/liveplay/showmode", "/liveplay/project/name", "/liveplay/notify/*"}};
        d.tf = true;
        const SinkId did = subs.set_destinations({d}).front().first;
        subs.take(1, t0, {});
        subs.take(did, t0, {});
        subs.set_merges({{did, 1}});
        check("a destination at a client's address sends through it", subs.status(did) && subs.status(did)->merged_into == 1 &&
                                                                         subs.take(did, t0 + 20ms, {}).empty());
        auto ms = opened(subs.take(1, t0 + 20ms, {}));
        check("...the client is sent what either reaches, each once, as the destination asks (T/F)",
              value_of(ms, "/liveplay/showmode") == "T" && value_of(ms, "/liveplay/project/name") == "s:Show", addresses(ms));
        subs.offer({val("/liveplay/showmode", i(0), ValueClass::state, true)}, false);
        SinkOptions ints;
        ints.tf = false;
        ms = opened(subs.take(1, t0 + 40ms, ints));
        check("...a change once, and the client's own choice first", value_of(ms, "/liveplay/showmode") == "i:0" && ms.size() == 1,
              addresses(ms));
        subs.event(Message{"/liveplay/notify/item_added", {s("u-4")}});
        ms = opened(subs.take(1, t0 + 60ms, {}));
        check("...and the destination's notifications", value_of(ms, "/liveplay/notify/item_added") == "s:u-4" &&
                                                            subs.take(did, t0 + 60ms, {}).empty());
        subs.set_merges({});
        ms = opened(subs.take(did, t0 + 80ms, {}));
        check("when the merge ends the destination is sent everything again, for itself",
              value_of(ms, "/liveplay/showmode") == "F" && value_of(ms, "/liveplay/project/name") == "s:Show", addresses(ms));
        subs.set_merges({{did, 7}});
        ms = opened(subs.take(7, t0 + 100ms, {}));
        check("a client with no subscriptions of its own sends for it",
              value_of(ms, "/liveplay/showmode") == "F" && value_of(ms, "/liveplay/project/name") == "s:Show", addresses(ms));
        subs.forget(7);
        ms = opened(subs.take(did, t0 + 120ms, {}));
        check("...and when that client goes the destination sends for itself", subs.status(did)->merged_into == 0 &&
                                                                                   value_of(ms, "/liveplay/project/name") == "s:Show",
              addresses(ms));
        subs.set_merges({{did, 1}});
        subs.take(1, t0 + 140ms, {});  // nothing waits for it now
        check("unsubscribing all keeps a client's sink while it sends for a destination",
              subs.unsubscribe(1, std::nullopt) == 1 && subs.status(1).has_value());
        subs.offer({val("/liveplay/showmode", i(1), ValueClass::state, true)}, false);
        ms = opened(subs.take(1, t0 + 160ms, {}));
        check("...and a change still reaches the destination through it", value_of(ms, "/liveplay/showmode") == "T" && ms.size() == 1,
              addresses(ms));
    }

    // ---- What the watcher is given ---------------------------------------------------------------
    {
        Subscriptions subs{map()};
        const auto g0 = subs.watched().generation;
        subs.subscribe(1, "//", std::nullopt);
        subs.subscribe(2, "//", std::nullopt);
        const auto w = subs.watched();
        check("each pattern is watched once", w.patterns.size() == 1 && w.generation != g0);
        check("...// may reach a time value: the default rate", w.time_hz == kDefaultTimeHz);
        subs.unsubscribe(2, std::nullopt);
        check("...and the patterns' generation moves with them", subs.watched().generation != w.generation);
    }

    // ---- What a frame makes stale -----------------------------------------------------------------
    {
        const auto routes = [](std::string_view what) {
            std::string out;
            for (const auto r : stale_after(what).routes) out += (out.empty() ? "" : " ") + std::string{r};
            return out;
        };
        check("a playlist change: the summary, the tabs, the selection, a load's progress",
              routes("item_added") == "/api/state/summary /api/project/tabs /api/selection /api/project/progress",
              routes("item_added"));
        check("a cue's state: the summary", routes("cue_state") == "/api/state/summary");
        check("an output's gain: every output's", routes("output_channel_gain_changed") == "/api/master/channels/");
        check("an event plugin firing moves no value", !stale_after("event_fired").pass);
        check("a show loaded, frames lost, an op this build doesn't know: everything",
              stale_after("project_loaded").all && stale_after("overflow").all && stale_after("not_an_op").all);
    }

    // ---- The watcher's passes ---------------------------------------------------------------------
    {
        FakeApi api;
        fake_show(api);
        Counters counters;
        Shared shared{Settings{}, counters};
        Subscriptions subs{map(), &counters};
        Watch watch{api, nullptr, subs, shared};
        check("with nothing subscribed a pass reads nothing", watch.pass_now() == 0 && api.requests.empty());

        subs.subscribe(1, "/liveplay/showmode", std::nullopt);
        subs.subscribe(1, "/liveplay/version", std::nullopt);
        subs.subscribe(1, "/liveplay/cue/*/elapsed", 10.0);
        const auto read = watch.pass_now();
        SinkOptions tf = tcp();
        tf.tf          = true;
        auto ms = opened(subs.take(1, t0, tf));
        check("a pass reads every value a pattern reaches", read >= 6 && value_of(ms, "/liveplay/showmode") == "T" &&
                                                                value_of(ms, "/liveplay/version") == "s:2.7.0" &&
                                                                value_of(ms, "/liveplay/cue/1/elapsed") == "f:5.25" &&
                                                                value_of(ms, "/liveplay/cue/3/elapsed") == "f:1" &&
                                                                value_of(ms, "/liveplay/cue/current/elapsed") == "f:5.25",
              std::format("{} read: {}", read, addresses(ms)));
        check("...the summary read once a pass", api.count("/api/state/summary") == 1);
        check("...the ceiling is the server's meterHz", subs.ceiling() == 20);

        watch.pass_now();
        check("a second pass reads nothing it has fresh, and sends nothing",
              api.count("/api/state/summary") == 1 && api.count("/api/ui/showmode") == 1 && subs.take(1, t0 + 1s, tf).empty());

        api.set("GET /api/ui/showmode", {200, json{{"enabled", false}}, {}});
        watch.changed("show_mode_changed");
        watch.pass_now();
        ms = opened(subs.take(1, t0 + 2s, tf));
        check("a frame makes its routes stale: read again, the change sent",
              api.count("/api/ui/showmode") == 2 && value_of(ms, "/liveplay/showmode") == "F" && ms.size() == 1, addresses(ms));

        const int showmode_reads = api.count("/api/ui/showmode");
        const int summaries      = api.count("/api/state/summary");
        api.summary()["playing"][0]["elapsedSec"] = 6.5;
        const auto ticked = watch.pass_now(true);
        ms = opened(subs.take(1, t0 + 3s, tf));
        check("a time pass reads the summary again, and offers the time values alone",
              api.count("/api/state/summary") == summaries + 1 && api.count("/api/ui/showmode") == showmode_reads &&
                  value_of(ms, "/liveplay/cue/1/elapsed") == "f:6.5" && ticked < read,
              std::format("{} offered: {}", ticked, addresses(ms)));

        const auto known = subs.known();
        api.set("GET /api/state/summary", {500, json{{"error", "busy"}}, {}});
        watch.changed("cue_state");
        watch.pass_now();
        check("a read that fails keeps what is known, and sends nothing",
              subs.known() == known && subs.take(1, t0 + 4s, tf).empty(), std::format("{} then {}", known, subs.known()));
        fake_show(api);
        api.summary()["playing"][0]["elapsedSec"] = 6.5;   // as it was before the failure
        api.set("GET /api/ui/showmode", {200, json{{"enabled", false}}, {}});
        watch.changed("cue_state");
        watch.pass_now();
        ms = opened(subs.take(1, t0 + 5s, tf));
        check("...and once it answers again, what didn't change isn't sent again", ms.empty(), addresses(ms));
        api.set("GET /api/ui/showmode", {500, json{{"error", "busy"}}, {}});
        watch.changed("show_mode_changed");
        watch.pass_now();
        api.set("GET /api/ui/showmode", {200, json{{"enabled", false}}, {}});
        watch.changed("show_mode_changed");
        watch.pass_now();
        ms = opened(subs.take(1, t0 + 6s, tf));
        check("a leaf whose route fails keeps its value: answering again, it isn't sent again", ms.empty(), addresses(ms));
    }

    // ---- The watcher's thread ------------------------------------------------------------------------
    {
        FakeApi api;
        fake_show(api);
        Counters counters;
        Shared shared{Settings{}, counters};
        Subscriptions subs{map(), &counters};
        subs.subscribe(1, "/liveplay/showmode", std::nullopt);
        subs.subscribe(1, "/liveplay/cue/1/elapsed", 10.0);
        Watch watch{api, nullptr, subs, shared};
        watch.start();
        watch.kick();
        const auto wait_for = [&](auto ok, std::chrono::milliseconds most) {
            const auto start = Clock::now();
            while (!ok() && Clock::now() - start < most) std::this_thread::sleep_for(2ms);
            return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
        };
        wait_for([&] { return watch.stats().passes > 0; }, 1000ms);
        const auto before = watch.stats().passes;
        watch.changed("show_mode_changed");
        const auto took = wait_for([&] { return watch.stats().passes > before; }, 1000ms);
        check("after a frame the thread passes within a few milliseconds", watch.stats().passes > before && took < 100ms,
              std::format("{} ms", took.count()));
        const auto ticks = watch.stats().time_passes;
        std::this_thread::sleep_for(1000ms);
        const auto per_second = watch.stats().time_passes - ticks;
        check("while a cue is on air it reads the time values at their rate (10 Hz)", per_second >= 8 && per_second <= 12,
              std::format("{} in 1 s", per_second));
        {
            std::lock_guard lk{api.mutex};
            api.summary()["playing"] = json::array();
        }
        watch.changed("cue_state");
        wait_for([&] { return false; }, 300ms);
        const auto stopped = watch.stats().time_passes;
        std::this_thread::sleep_for(500ms);
        check("...and stops when nothing is", watch.stats().time_passes == stopped,
              std::format("{} more", watch.stats().time_passes - stopped));
        watch.stop();
    }

    std::printf("\n%s (%d failed)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}

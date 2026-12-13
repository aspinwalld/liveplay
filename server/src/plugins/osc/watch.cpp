// =============================================================================
// plugins/osc/watch.cpp — see watch.hpp
// =============================================================================
#include "watch.hpp"

#include "liveplay/logger.hpp"

#include <algorithm>
#include <cmath>
#include <exception>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

constexpr std::string_view kSummary  = "/api/state/summary";
constexpr std::string_view kProgress = "/api/project/progress";

bool contains(std::initializer_list<std::string_view> list, std::string_view what) {
    return std::find(list.begin(), list.end(), what) != list.end();
}

} // namespace

Staleness stale_after(std::string_view what) {
    Staleness s;
    // The show itself is the state model's (state.hpp): these change it, and
    // what is read beside it.
    if (contains({"item_added", "item_updated", "item_removed", "items_reordered", "cart_slot_set",
                  "cart_slot_cleared", "settings_patched", "tabs_changed", "cart_keys_changed",
                  "event_connections_changed", "waveform_ready", "waveform_failed"},
                 what)) {
        s.routes = {kSummary, "/api/project/tabs", "/api/selection", kProgress};
    } else if (what == "cue_state" || what == "next_item_set") {
        s.routes = {kSummary};
    } else if (what == "master_gain_changed") {
        s.routes = {"/api/master/gain", kSummary};
    } else if (what == "limiter_changed") {
        s.routes = {"/api/master/limiter", kSummary};
    } else if (what == "output_channel_gain_changed") {
        s.routes = {"/api/master/channels/"};
    } else if (what == "selection_changed") {
        s.routes = {"/api/selection", kSummary};
    } else if (what == "show_mode_changed") {
        s.routes = {"/api/ui/showmode", kSummary};
    } else if (what == "locale_changed") {
        s.routes = {"/api/ui/locale", kSummary};
    } else if (contains({"buses_patched", "outputs_changed", "bus_pfl_changed", "bus_pfl_cleared"}, what)) {
        s.routes = {"/api/buses", kSummary};
    } else if (contains({"monitor_mono_changed", "preview_started", "preview_stopped"}, what)) {
        s.routes = {"/api/preview", "/api/buses", kSummary};
    } else if (what == "advance_pending") {
        // The wait is the state model's; the pass reads it from there.
    } else if (what == "event_fired") {
        s.pass = false;   // an event plugin ran: no value moves
    } else {
        // A show loaded or replaced, the session seeded again, frames lost,
        // or an op this build doesn't know: everything is read again.
        s.all = true;
    }
    return s;
}

Watch::Watch(ApiClient& api, State* state, Subscriptions& subs, Shared& shared)
    : api_(api), state_(state), subs_(subs), shared_(shared), map_(AddressMap::embedded()),
      handlers_(handler_table()) {}

Watch::~Watch() { stop(); }

void Watch::start() {
    std::lock_guard lk{mutex_};
    if (thread_.joinable() || stopping_) return;
    thread_ = std::thread([this] { run(); });
}

void Watch::stop() {
    {
        std::lock_guard lk{mutex_};
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Watch::changed(std::string_view what) {
    const Staleness st = stale_after(what);
    if (!st.pass) return;
    {
        std::lock_guard lk{mutex_};
        if (st.all) all_stale_ = true;
        for (const auto r : st.routes) stale_.insert(std::string{r});
        if (!pending_) {
            pending_       = true;
            pending_since_ = Clock::now();
        }
    }
    cv_.notify_one();
}

void Watch::kick() {
    {
        std::lock_guard lk{mutex_};
        if (!pending_) {
            pending_       = true;
            pending_since_ = Clock::now();
        }
    }
    cv_.notify_one();
}

Watch::Stats Watch::stats() const {
    std::lock_guard lk{mutex_};
    return stats_;
}

std::size_t Watch::pass_now(bool time_only) {
    std::set<std::string> stale;
    bool all = false;
    {
        std::lock_guard lk{mutex_};
        stale.swap(stale_);
        all        = all_stale_;
        all_stale_ = false;
        pending_   = false;
    }
    return pass(time_only, stale, all);
}

void Watch::run() {
    Clock::time_point next_backstop = Clock::now() + kBackstop;
    std::optional<Clock::time_point> next_time;
    Clock::time_point failure_logged{};
    for (;;) {
        bool time_only = false;
        std::set<std::string> stale;
        bool all = false;
        {
            std::unique_lock lk{mutex_};
            for (;;) {
                if (stopping_) return;
                const auto now      = Clock::now();
                const bool ticking  = time_hz_ > 0 && on_air_ && next_time;
                if (pending_ && now >= pending_since_ + kDebounce) break;
                if (now >= next_backstop) break;
                if (ticking && now >= *next_time) {
                    time_only = true;
                    break;
                }
                auto until = next_backstop;
                if (pending_) until = std::min(until, pending_since_ + kDebounce);
                if (ticking) until = std::min(until, *next_time);
                cv_.wait_until(lk, until);
            }
            if (!time_only) {
                stale.swap(stale_);
                all        = all_stale_;
                all_stale_ = false;
                pending_   = false;
            }
        }
        const auto now = Clock::now();
        try {
            if (!time_only) check_tokens(now);
            pass(time_only, stale, all);
        } catch (const std::exception& e) {
            if (now - failure_logged >= std::chrono::minutes{1}) {
                failure_logged = now;
                Logger::error("OSC: reading what subscribers are sent failed: {}", e.what());
            }
        }
        if (!time_only) next_backstop = Clock::now() + kBackstop;
        if (time_hz_ > 0 && on_air_) {
            const auto period =
                std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / time_hz_));
            const auto after = Clock::now();
            // Its own beat: one period on from the last tick, unless that is
            // already behind (starting, or a slow pass).
            if (!next_time || after - *next_time > period) next_time = after + period;
            else if (time_only) *next_time += period;
        } else {
            next_time.reset();
        }
    }
}

void Watch::check_tokens(Clock::time_point now) {
    if (now - tokens_checked_ < std::chrono::seconds{1}) return;
    tokens_checked_ = now;
    if (!api_.auth_required()) return;
    struct Holder {
        ClientId    id;
        std::string token, label;
    };
    std::vector<Holder> holders;
    const auto sinks = subs_.sinks();
    {
        std::lock_guard lk{shared_.mutex};
        for (const SinkId id : sinks) {
            if (is_destination(id)) continue;
            if (const Client* c = shared_.clients.find(id)) holders.push_back({id, c->token, c->label()});
        }
    }
    for (const auto& h : holders) {
        if (!h.token.empty() && api_.token_is_api(h.token).value_or(false)) continue;
        if (subs_.patterns_of(h.id) == 0) continue;
        subs_.forget(h.id);
        {
            std::lock_guard lk{shared_.mutex};
            if (Client* c = shared_.clients.find(h.id); c && c->token == h.token) c->token.clear();
        }
        Logger::info("OSC: {} is sent nothing more: {}.", h.label,
                     h.token.empty() ? "LivePlay's login is on and it hasn't connected with an API token"
                                     : "the API token it connected with is no longer valid");
    }
}

std::size_t Watch::pass(bool time_only, const std::set<std::string>& stale, bool all_stale) {
    const auto started = Clock::now();
    const auto w       = subs_.watched();
    if (w.patterns.empty()) {
        cache_.clear();
        templates_.clear();
        generation_ = 0;
        time_hz_    = 0;
        on_air_     = false;
        return 0;
    }
    time_hz_ = w.time_hz;
    if (w.generation != generation_) {
        // The map's leaves any pattern may reach (meters are WP10's).
        templates_.clear();
        for (const auto& a : map_.addresses()) {
            if (a.kind != Kind::leaf || value_class(a) == ValueClass::meter) continue;
            if (std::any_of(w.patterns.begin(), w.patterns.end(),
                            [&](const liveplay::osc::Pattern& p) { return AddressMap::could_match(p.text(), a); }))
                templates_.push_back(&a);
        }
        generation_ = w.generation;
    }

    // What the frames made stale, and what is too old, is read again.
    if (all_stale) {
        cache_.clear();
    } else {
        for (const auto& r : stale) {
            if (r.ends_with('/')) std::erase_if(cache_, [&](const auto& e) { return e.first.starts_with(r); });
            else cache_.erase(r);
        }
    }
    std::erase_if(cache_, [&](const auto& e) {
        const auto age = e.first == kSummary || e.first == kProgress ? kSummaryAge : kRouteAge;
        return started - e.second.at >= age;
    });
    // A tick of the time values reads the summary: that is what moves.
    if (time_only) cache_.erase(std::string{kSummary});

    Show show{api_, state_};
    for (const auto& [path, c] : cache_) show.seed(path, c.body);
    const Who who{0, Transport::udp, Role::read, {}, "OSC subscriptions", false, {}, false};
    ClientApi api{api_, {}};
    const Parsed none;

    std::vector<Reading> readings;
    bool complete = !time_only;
    for (const Address* a : templates_) {
        const ValueClass cls = value_class(*a);
        if (time_only && cls != ValueClass::time) continue;
        std::string why;
        std::optional<std::vector<std::pair<std::string, Target>>> forms;
        if (a->handler == "system.version") forms.emplace().emplace_back(a->address, Target{});
        else forms = show.concrete(*a, why);
        if (!forms) {
            // A read failed: what is known of these stands.
            complete = false;
            continue;
        }
        for (const auto& [address, t] : *forms) {
            if (std::none_of(w.patterns.begin(), w.patterns.end(),
                             [&](const liveplay::osc::Pattern& p) { return p.matches(address); }))
                continue;
            Reading r;
            r.address = address;
            r.cls     = cls;
            r.boolean = boolean_leaf(map_, *a, t);
            if (a->handler == "system.version") {
                r.unread = true;
                if (const json* s = show.summary(why))
                    if (const auto server = s->find("server"); server != s->end() && server->is_object())
                        if (const auto v = server->find("version"); v != server->end() && v->is_string()) {
                            r.value  = liveplay::osc::Arg::string(v->get<std::string>());
                            r.unread = false;
                        }
            } else if (const auto h = handlers_.find(a->handler); h == handlers_.end()) {
                r.unread = true;
            } else {
                const liveplay::osc::Message m{address, {}};
                const Call call{map_, who, *a, m, none, t, api, show};
                Outcome o;
                try {
                    o = h->second(call);
                } catch (const std::exception&) {
                    o = Outcome::error("failed");
                }
                if (o.answer && !o.answer->args.empty()) r.value = o.answer->args.front();
                else if (!o.absent) r.unread = true;   // absent: nothing there to send
            }
            readings.push_back(std::move(r));
        }
    }
    const std::size_t n = readings.size();
    subs_.offer(readings, complete);

    // Kept for the next pass, until a frame or their age says otherwise.
    const auto read_at = Clock::now();
    for (auto& [path, body] : show.answered()) {
        const auto it = cache_.find(path);
        if (it == cache_.end() || it->second.body != body) cache_[path] = Cached{std::move(body), read_at};
    }

    // The ceiling on rates, and whether anything is on air for the time values.
    if (time_hz_ > 0 || cache_.contains(std::string{kSummary})) {
        std::string why;
        if (const json* s = show.summary(why)) {
            if (const auto server = s->find("server"); server != s->end() && server->is_object())
                if (const auto hz = server->find("meterBroadcastHz"); hz != server->end() && hz->is_number_integer())
                    subs_.set_ceiling(hz->get<int>());
            const auto playing = s->find("playing");
            on_air_ = playing != s->end() && playing->is_array() && !playing->empty();
            if (!on_air_ && state_) on_air_ = state_->advance().pending;
            if (!cache_.contains(std::string{kSummary}))
                for (auto& [path, body] : show.answered())
                    if (path == kSummary) cache_[path] = Cached{std::move(body), read_at};
        }
    }

    std::lock_guard lk{mutex_};
    if (time_only) {
        ++stats_.time_passes;
    } else {
        ++stats_.passes;
        stats_.last_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        stats_.watched = n;
    }
    return n;
}

} // namespace liveplay::plugins::osc

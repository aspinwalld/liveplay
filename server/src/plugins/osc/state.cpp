// =============================================================================
// plugins/osc/state.cpp — see state.hpp
// =============================================================================
#include "state.hpp"

#include "liveplay/logger.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

std::string str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

double number(const json& j, const char* key, double fallback) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const double v = it->get<double>();
    return std::isfinite(v) ? v : fallback;
}

CueInfo cue_info(const json& it, std::vector<int> index, bool cart_only) {
    CueInfo c;
    c.uuid      = str(it, "uuid");
    c.index     = std::move(index);
    c.type      = str(it, "type");
    c.name      = str(it, "displayName");
    c.color     = str(it, "color");
    c.volume    = number(it, "volume", 1.0);
    c.duration  = number(it, "duration", 0.0);
    c.in_point  = number(it, "inPoint", 0.0);
    c.out_point = number(it, "outPoint", 0.0);
    c.cart_only = cart_only;
    return c;
}

// The meters frame comes every broadcast tick and nothing here needs more
// than the newest. Its keys are written sorted, so "type" is the last one; a
// frame this misses is only queued like any other.
bool is_meters(const std::string& frame) {
    constexpr std::string_view tail = R"("type":"meters"})";
    return frame.size() >= tail.size() && std::string_view{frame}.substr(frame.size() - tail.size()) == tail;
}

bool op_name(std::string_view op) {
    return !op.empty() && std::all_of(op.begin(), op.end(), [](char c) { return (c >= 'a' && c <= 'z') || c == '_'; });
}

} // namespace

bool changes_document(std::string_view op) {
    for (const std::string_view o : {"project_changed", "project_migrated", "item_added", "item_updated", "item_removed",
                                     "items_reordered", "cart_slot_set", "cart_slot_cleared", "settings_patched",
                                     "tabs_changed", "cart_keys_changed", "event_connections_changed"})
        if (op == o) return true;
    return false;
}

bool connection_scoped(std::string_view op) {
    return op == "meter_hz_changed" || op == "prefs_changed" || op == "client_views" || op == "client_view_id";
}

const CueInfo* Document::find(std::string_view uuid) const {
    const auto it = by_uuid_.find(std::string{uuid});
    if (it == by_uuid_.end()) return nullptr;
    const auto& [cart, k] = it->second;
    return cart ? &cart_only[k] : &cues[k];
}

void Document::index_uuids() {
    by_uuid_.clear();
    for (std::size_t k = 0; k < cues.size(); ++k) by_uuid_.emplace(cues[k].uuid, std::pair{false, k});
    // A uuid in the playlist wins over the same one among the cart-only items.
    for (std::size_t k = 0; k < cart_only.size(); ++k) by_uuid_.emplace(cart_only[k].uuid, std::pair{true, k});
}

int display_start_of(const json& header) {
    const auto s = header.find("settings");
    if (s == header.end() || !s->is_object()) return 0;
    const auto v = s->find("indexDisplayStart");
    if (v == s->end() || !v->is_number()) return 0;
    const double d = v->get<double>();
    if (!std::isfinite(d) || d < 0) return 0;
    return static_cast<int>(std::min(std::trunc(d), 1'000'000.0));
}

std::shared_ptr<const Document> read_document(ApiClient& api, std::string& why) {
    auto doc = std::make_shared<Document>();
    const ApiResponse h = api.request("GET", "/api/project/header");
    if (h.status != 200 || !h.body.is_object()) {
        why = h.status ? std::format("LivePlay answered HTTP {} when asked for the show's settings", h.status)
                       : std::format("LivePlay didn't answer when asked for the show's settings ({})", h.error);
        return nullptr;
    }
    doc->header        = h.body;
    doc->display_start = display_start_of(doc->header);
    if (const auto c = doc->header.find("cartOnlyItems"); c != doc->header.end() && c->is_array())
        for (const auto& it : *c)
            if (it.is_object() && !str(it, "uuid").empty()) doc->cart_only.push_back(cue_info(it, {}, true));

    std::vector<int> path;
    std::size_t base = 0;   // the page's first top-level index
    const auto walk = [&](auto&& self, const json& items) -> void {
        if (!items.is_array()) return;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const json& it = items[i];
            path.push_back(static_cast<int>(path.empty() ? base + i : i));
            if (it.is_object()) {
                if (!str(it, "uuid").empty()) doc->cues.push_back(cue_info(it, path, false));
                if (str(it, "type") == "group")
                    if (const auto c = it.find("children"); c != it.end()) self(self, *c);
            }
            path.pop_back();
        }
    };
    // Paged as the API serves it: a show of any length, 1000 items a request.
    int offset = 0;
    for (int guard = 0; guard < 10'000; ++guard) {
        const ApiResponse r = api.request("GET", std::format("/api/project/items?offset={}&limit=1000", offset));
        if (r.status != 200 || !r.body.is_object()) {
            why = r.status ? std::format("LivePlay answered HTTP {} when asked for the playlist", r.status)
                           : std::format("LivePlay didn't answer when asked for the playlist ({})", r.error);
            return nullptr;
        }
        const json items = r.body.value("items", json::array());
        const auto total = static_cast<int>(number(r.body, "total", 0));
        base = static_cast<std::size_t>(offset);
        walk(walk, items);
        const int got = items.is_array() ? static_cast<int>(items.size()) : 0;
        offset += got;
        if (got == 0 || offset >= total) break;
    }
    doc->index_uuids();
    return doc;
}

State::State(ApiClient& api, bool subscribe, StateClock::duration max_age) : api_(api), max_age_(max_age) {
    if (subscribe) subscription_ = api_.on_frame([this](std::string frame) { deliver(std::move(frame)); });
}

State::~State() {
    stop();
    // The session first: once it is gone no frame arrives, and the rest can go.
    subscription_.reset();
}

void State::start() {
    std::lock_guard lk{queue_mutex_};
    if (thread_.joinable() || stopping_) return;
    thread_ = std::thread([this] { run(); });
}

void State::stop() {
    {
        std::lock_guard lk{queue_mutex_};
        stopping_ = true;
    }
    queue_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void State::set_sink(Sink sink) {
    std::lock_guard lk{mutex_};
    sink_ = std::move(sink);
}

void State::set_on_change(Changed changed) {
    std::lock_guard lk{mutex_};
    changed_ = std::move(changed);
}

void State::deliver(std::string frame) {
    const auto now = StateClock::now();
    {
        std::lock_guard lk{queue_mutex_};
        if (is_meters(frame)) {
            meters_ = Queued{now, std::move(frame)};
            return;   // nothing waits on meters (WP10 reads them)
        }
        if (queue_.size() >= kMaxQueued) {
            // Behind by this much: everything is read again, nothing is
            // half-applied.
            queue_.clear();
            overflowed_ = true;
        } else {
            queue_.push_back({now, std::move(frame)});
        }
    }
    queue_cv_.notify_one();
}

void State::run() {
    for (;;) {
        {
            std::unique_lock lk{queue_mutex_};
            queue_cv_.wait(lk, [&] { return stopping_ || overflowed_ || !queue_.empty(); });
            if (stopping_) return;
        }
        try {
            sync();
        } catch (const std::exception& e) {
            Logger::error("OSC: applying LivePlay's changes failed: {}", e.what());
        }
    }
}

void State::sync() {
    std::lock_guard lk{mutex_};
    std::deque<Queued> batch;
    bool overflowed = false;
    {
        std::lock_guard q{queue_mutex_};
        batch.swap(queue_);
        overflowed  = overflowed_;
        overflowed_ = false;
        meters_.reset();
    }
    if (overflowed) {
        ++stats_.overflows;
        invalidate_locked();
        changed_locked("overflow");
        Logger::warn("OSC: more than {} of LivePlay's changes waited at once; everything is read again.", kMaxQueued);
    }
    for (const auto& q : batch) apply_locked(q);
}

void State::apply_locked(const Queued& q) {
    json f;
    try {
        f = json::parse(q.frame);
    } catch (const std::exception&) {
        ++stats_.malformed;
        return;
    }
    if (!f.is_object()) {
        ++stats_.malformed;
        return;
    }
    ++stats_.frames;
    const std::string type = str(f, "type");
    if (type == "doc_patch") {
        doc_patch_locked(f, q.at);
    } else if (type == "playback_snapshot") {
        // The session's first frame, and its first after LivePlay could not
        // reach it: what was kept may be from before, so it is read again.
        invalidate_locked();
        changed_locked(type);
    } else if (type == "cue_state") {
        // A cue started, stopped, paused or faded: nothing kept here moves,
        // but what subscribers are sent may.
        changed_locked(type);
    }
}

void State::doc_patch_locked(const json& f, StateClock::time_point at) {
    const std::string op = str(f, "op");
    if (changes_document(op)) ++generation_;
    if (op == "advance_pending") {
        Advance a;
        a.from_uuid = str(f, "fromUuid");
        a.pending   = !a.from_uuid.empty();
        const double ms = std::max(0.0, number(f, "dueInMs", 0.0));
        if (a.pending) a.due = at + std::chrono::milliseconds{static_cast<long long>(std::min(ms, 1e12))};
        advance_ = a;
    } else if (op == "project_changed") {
        // A show loaded, closed or replaced: no wait of the old one runs on.
        advance_ = {};
    }
    if (op_name(op) && !connection_scoped(op)) {
        json body = f;
        body.erase("type");
        notify_locked({"/liveplay/notify/" + op,
                       {liveplay::osc::Arg::string(body.dump(-1, ' ', false, json::error_handler_t::replace))}});
    }
    if (op == "item_added" || op == "item_removed" || op == "items_reordered" || op == "project_changed")
        notify_locked({"/liveplay/cuelist/changed", {}});
    if (op == "tabs_changed") notify_locked({"/liveplay/tabs/changed", {}});
    if (op_name(op) && !connection_scoped(op)) changed_locked(op);
}

void State::invalidate_locked() {
    ++generation_;
    advance_ = {};
}

void State::changed_locked(std::string_view what) {
    if (!changed_) return;
    try {
        changed_(what);
    } catch (const std::exception& e) {
        Logger::error("OSC: passing on a change ({}) failed: {}", what, e.what());
    }
}

void State::notify_locked(const liveplay::osc::Message& m) {
    if (!sink_) return;
    ++stats_.notified;
    try {
        sink_(m);
    } catch (const std::exception& e) {
        Logger::error("OSC: passing on {} failed: {}", m.address, e.what());
    }
}

std::shared_ptr<const Document> State::document(std::string& why) {
    sync();
    const auto fresh = [&] {
        return document_ && document_generation_ == generation_ && StateClock::now() - document_at_ < max_age_;
    };
    {
        std::lock_guard lk{mutex_};
        if (fresh()) return document_;
    }
    // One read at a time; a lane that waited here finds the one just made.
    std::lock_guard fetch{fetch_mutex_};
    sync();
    std::uint64_t generation = 0;
    {
        std::lock_guard lk{mutex_};
        if (fresh()) return document_;
        generation = generation_;
    }
    const auto started = StateClock::now();
    auto doc = read_document(api_, why);
    if (!doc) return nullptr;
    // A change whose frame came while it was read leaves it stale for the
    // next message; this one has what was there when it asked.
    sync();
    std::lock_guard lk{mutex_};
    document_            = doc;
    document_at_         = started;
    document_generation_ = generation;
    ++stats_.document_reads;
    return doc;
}

Advance State::advance() {
    sync();
    std::lock_guard lk{mutex_};
    return advance_;
}

State::Stats State::stats() const {
    std::lock_guard lk{mutex_};
    return stats_;
}

} // namespace liveplay::plugins::osc

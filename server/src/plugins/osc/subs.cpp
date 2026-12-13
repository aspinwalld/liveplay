// =============================================================================
// plugins/osc/subs.cpp — see subs.hpp
// =============================================================================
#include "subs.hpp"

#include "replies.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <set>
#include <stdexcept>

namespace liveplay::plugins::osc {

namespace {

using liveplay::osc::Arg;
using liveplay::osc::Message;
using json = nlohmann::json;

constexpr std::string_view kMeterRoot  = "/liveplay/meter/";
constexpr std::string_view kNotifyRoot = "/liveplay/notify/";

bool same(const Arg& a, const Arg& b) {
    if (a.type != b.type) return false;
    switch (a.type) {
        case 'i': case 'c': case 'r': case 'm': return a.i == b.i;
        case 'h': return a.h == b.h;
        case 't': return a.t == b.t;
        case 'f': return std::memcmp(&a.f, &b.f, sizeof a.f) == 0;
        case 'd': return std::memcmp(&a.d, &b.d, sizeof a.d) == 0;
        case 's': case 'S': case 'b': return a.s == b.s;
        default: return true;   // T F N I carry nothing more
    }
}

// What one sink is sent for a value: a bool leaf as T/F when it asked.
Message message_for(const std::string& address, const Arg& arg, bool boolean, bool tf) {
    if (boolean && tf && (arg.type == 'i' || arg.type == 'h'))
        return Message{address, {Arg::boolean(arg.type == 'i' ? arg.i != 0 : arg.h != 0)}};
    return Message{address, {arg}};
}

void put_be32(std::string& out, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>((v >> shift) & 0xFF);
}

// Messages (each already encoded) packed into bundles of at most
// kBundleBytes; one too big for a bundle of its own goes alone, as itself.
std::vector<std::string> bundled(std::vector<std::string> messages) {
    std::vector<std::string> out;
    std::string current;
    const auto start = [&] {
        current.assign("#bundle\0", 8);
        for (int k = 0; k < 7; ++k) current += '\0';
        current += '\x01';   // timetag 1: immediately
    };
    for (auto& m : messages) {
        if (16 + 4 + m.size() > kBundleBytes) {
            out.push_back(std::move(m));
            continue;
        }
        if (!current.empty() && current.size() + 4 + m.size() > kBundleBytes) {
            out.push_back(std::move(current));
            current.clear();
        }
        if (current.empty()) start();
        put_be32(current, static_cast<std::uint32_t>(m.size()));
        current += m;
    }
    if (!current.empty()) out.push_back(std::move(current));
    return out;
}

std::string text_member(const json& e, const char* key, std::string fallback, const std::string& where) {
    const auto it = e.find(key);
    if (it == e.end() || it->is_null()) return fallback;
    if (!it->is_string()) throw std::invalid_argument(std::format("{}.{} is not text", where, key));
    return it->get<std::string>();
}

long long int_member(const json& e, const char* key, long long fallback, long long lo, long long hi,
                     const std::string& where) {
    const auto it = e.find(key);
    if (it == e.end() || it->is_null()) return fallback;
    if (!it->is_number_integer() || it->get<long long>() < lo || it->get<long long>() > hi)
        throw std::invalid_argument(std::format("{}.{} is not a whole number in range", where, key));
    return it->get<long long>();
}

bool bool_member(const json& e, const char* key, bool fallback, const std::string& where) {
    const auto it = e.find(key);
    if (it == e.end() || it->is_null()) return fallback;
    if (!it->is_boolean()) throw std::invalid_argument(std::format("{}.{} is not true or false", where, key));
    return it->get<bool>();
}

} // namespace

ValueClass value_class(const Address& a) {
    const std::string c = a.entry.value("class", std::string{"state"});
    if (c == "time") return ValueClass::time;
    if (c == "meter") return ValueClass::meter;
    return ValueClass::state;
}

std::vector<DestinationSpec> destinations_from(const json& list) {
    if (!list.is_array()) throw std::invalid_argument("osc.destinations is not a list");
    std::vector<DestinationSpec> out;
    for (std::size_t k = 0; k < list.size(); ++k) {
        const json& e = list[k];
        const std::string where = std::format("osc.destinations[{}]", k);
        if (!e.is_object()) throw std::invalid_argument(where + " is not an object");
        DestinationSpec d;
        d.name    = text_member(e, "name", "", where);
        d.host    = text_member(e, "host", "", where);
        d.port    = static_cast<std::uint16_t>(int_member(e, "port", 0, 1, 65535, where));
        d.enabled = bool_member(e, "enabled", true, where);
        if (const auto p = e.find("patterns"); p != e.end() && !p->is_null()) {
            if (!p->is_array()) throw std::invalid_argument(where + ".patterns is not a list");
            for (const auto& s : *p) {
                if (!s.is_string()) throw std::invalid_argument(where + ".patterns holds something not text");
                d.patterns.push_back(s.get<std::string>());
            }
        } else {
            d.patterns = {"//"};
        }
        d.time_hz  = static_cast<int>(int_member(e, "timeHz", 4, 1, 120, where));
        d.meter_hz = static_cast<int>(int_member(e, "meterHz", 10, 1, 120, where));
        const std::string booleans = text_member(e, "booleans", "int", where);
        if (booleans != "int" && booleans != "tf") throw std::invalid_argument(where + ".booleans is not int or tf");
        d.tf      = booleans == "tf";
        d.bundles = bool_member(e, "bundles", false, where);
        if (d.name.empty() || d.host.empty() || d.port == 0)
            throw std::invalid_argument(where + " needs a name, a host and a port");
        out.push_back(std::move(d));
    }
    return out;
}

Subscriptions::Subscriptions(const AddressMap& map, Counters* counters) : map_(map), counters_(counters) {}

void Subscriptions::set_limits(std::size_t max_patterns, long long bytes_per_second) {
    std::lock_guard lk{mutex_};
    max_patterns_     = std::max<std::size_t>(1, max_patterns);
    bytes_per_second_ = static_cast<double>(std::max<long long>(1, bytes_per_second));
}

void Subscriptions::set_ceiling(int hz) {
    std::lock_guard lk{mutex_};
    ceiling_ = std::clamp(hz, 1, 1000);
}

int Subscriptions::ceiling() const {
    std::lock_guard lk{mutex_};
    return ceiling_;
}

int Subscriptions::clamp_hz(int hz) const { return std::clamp(hz, 1, ceiling_); }

bool Subscriptions::reaches(const Sub& sub, std::string_view address, ValueClass cls) {
    // Meters only for a pattern that names them (D-10); notifications are
    // events, not values (event_reaches).
    if (cls == ValueClass::meter || address.starts_with(kMeterRoot))
        return sub.meters && sub.pattern.matches(address);
    if (address.starts_with(kNotifyRoot)) return false;
    return sub.pattern.matches(address);
}

bool Subscriptions::event_reaches(const Sub& sub, std::string_view address) {
    // Notifications only for a pattern that names them (D-39).
    if (address.starts_with(kNotifyRoot)) return sub.notify && sub.pattern.matches(address);
    return sub.pattern.matches(address);
}

std::optional<Subscriptions::Sub> Subscriptions::make_sub(std::string_view text, int hz, std::string& why) const {
    std::string error;
    auto pattern = liveplay::osc::Pattern::compile(text, &error);
    if (!pattern) {
        why = "that pattern can't match anything: " + error;
        return std::nullopt;
    }
    Sub s{std::string{text}, std::move(*pattern), hz};
    s.meters = text.starts_with(kMeterRoot);
    s.notify = text.starts_with(kNotifyRoot);
    for (const auto& a : map_.addresses())
        if (a.kind == Kind::leaf && value_class(a) == ValueClass::time && AddressMap::could_match(text, a)) {
            s.time = true;
            break;
        }
    return s;
}

std::string Subscriptions::reachable(std::string_view pattern) const {
    std::string why;
    const auto sub = make_sub(pattern, kDefaultTimeHz, why);
    if (!sub) return why;
    for (const auto& a : map_.addresses()) {
        if (!AddressMap::could_match(pattern, a)) continue;
        if (a.kind == Kind::leaf) {
            if (value_class(a) == ValueClass::meter && !sub->meters) continue;
            return {};
        }
        if (a.kind == Kind::out) {
            if (a.handler == "out.notify" && sub->notify) return {};
            if (a.handler == "out.cuelist_changed" || a.handler == "out.tabs_changed") return {};
        }
    }
    return std::format("{} reaches nothing a subscription can: a value, /liveplay/cuelist/changed, "
                       "/liveplay/tabs/changed, or /liveplay/notify/… named as such",
                       pattern);
}

int Subscriptions::reach(const Sink& s, SinkId id, std::string_view address, ValueClass cls) const {
    int best = -1;
    const auto consider = [&](const std::vector<Sub>& subs) {
        for (const auto& sub : subs)
            if (reaches(sub, address, cls)) best = std::max(best, cls == ValueClass::state ? 0 : clamp_hz(sub.hz));
    };
    consider(s.subs);
    if (!s.destination)
        if (const auto m = merged_.find(id); m != merged_.end())
            for (const SinkId did : m->second)
                if (const auto d = sinks_.find(did); d != sinks_.end()) consider(d->second.subs);
    return best;
}

void Subscriptions::index_merges() {
    merged_.clear();
    for (const auto& [id, d] : sinks_)
        if (d.destination && d.merged_into) merged_[d.merged_into].push_back(id);
}

void Subscriptions::queue(Sink& s, const std::string& address, int hz) {
    const auto [it, made] = s.waiting.try_emplace(address, hz);
    if (made) s.order.push_back(address);
    else it->second = std::max(it->second, hz);
}

std::size_t Subscriptions::snapshot(Sink& s, SinkId id, const Sub* only) {
    std::size_t n = 0;
    for (const auto& address : known_order_) {
        const auto it = known_.find(address);
        if (it == known_.end() || !it->second.present) continue;
        const Known& k = it->second;
        if (only && !reaches(*only, address, k.cls)) continue;
        const int hz = reach(s, id, address, k.cls);
        if (hz < 0) continue;
        queue(s, address, hz);
        ++n;
    }
    return n;
}

Subscriptions::Subscribed Subscriptions::subscribe(SinkId client, std::string_view pattern, std::optional<double> hz) {
    Subscribed out;
    if (auto why = reachable(pattern); !why.empty()) {
        out.error = std::move(why);
        return out;
    }
    int rate = kDefaultTimeHz;
    if (hz) {
        if (!std::isfinite(*hz) || *hz <= 0) {
            out.error = "the rate is in times a second, more than 0";
            return out;
        }
        rate = static_cast<int>(std::clamp(std::round(*hz), 1.0, 1000.0));
    }
    std::string why;
    auto sub = make_sub(pattern, rate, why);
    if (!sub) {
        out.error = std::move(why);
        return out;
    }
    std::lock_guard lk{mutex_};
    Sink& s = sinks_[client];
    const auto existing =
        std::find_if(s.subs.begin(), s.subs.end(), [&](const Sub& x) { return x.text == pattern; });
    if (existing == s.subs.end() && s.subs.size() >= max_patterns_) {
        out.error = std::format("this client has {} subscriptions already, the most it may hold "
                                "(osc.maxPatternsPerClient): unsubscribe one first",
                                s.subs.size());
        return out;
    }
    const Sub* added = nullptr;
    if (existing != s.subs.end()) {
        existing->hz = rate;
        out.again    = true;
        added        = &*existing;
    } else {
        s.subs.push_back(std::move(*sub));
        added = &s.subs.back();
    }
    bump_generation();
    out.hz   = clamp_hz(rate);
    out.sent = snapshot(s, client, added);
    return out;
}

std::size_t Subscriptions::unsubscribe(SinkId client, std::optional<std::string_view> pattern) {
    std::lock_guard lk{mutex_};
    const auto it = sinks_.find(client);
    if (it == sinks_.end()) return 0;
    Sink& s = it->second;
    std::size_t gone = 0;
    if (!pattern) {
        gone = s.subs.size();
        s.subs.clear();
    } else {
        const auto before = s.subs.size();
        std::erase_if(s.subs, [&](const Sub& x) { return x.text == *pattern; });
        gone = before - s.subs.size();
    }
    if (gone == 0) return 0;
    bump_generation();
    // What waits for it and no pattern it keeps reaches is not sent.
    std::deque<std::string> order;
    for (const auto& address : s.order) {
        const auto k = known_.find(address);
        const ValueClass cls = k == known_.end() ? ValueClass::state : k->second.cls;
        if (reach(s, client, address, cls) >= 0) order.push_back(address);
        else s.waiting.erase(address);
    }
    s.order = std::move(order);
    std::erase_if(s.events, [&](const Message& m) {
        return std::none_of(s.subs.begin(), s.subs.end(), [&](const Sub& x) { return event_reaches(x, m.address); });
    });
    // A client a destination is merged into keeps its sink: it sends for both.
    if (s.subs.empty() && s.events.empty() && s.order.empty() && !merged_.contains(client)) sinks_.erase(it);
    return gone;
}

void Subscriptions::forget(SinkId client) {
    std::lock_guard lk{mutex_};
    if (sinks_.erase(client)) bump_generation();
    std::vector<SinkId> freed;
    for (auto& [id, d] : sinks_)
        if (d.destination && d.merged_into == client) {
            d.merged_into = 0;
            freed.push_back(id);
        }
    index_merges();
    // A destination it sent for sends for itself again, everything it reaches.
    for (const SinkId id : freed) snapshot(sinks_[id], id, nullptr);
}

void Subscriptions::retain(const std::vector<SinkId>& clients) {
    const std::set<SinkId> here(clients.begin(), clients.end());
    std::lock_guard lk{mutex_};
    bool changed = false;
    for (auto it = sinks_.begin(); it != sinks_.end();) {
        if (!it->second.destination && !here.contains(it->first)) {
            it      = sinks_.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (!changed) return;
    bump_generation();
    std::vector<SinkId> freed;
    for (auto& [id, d] : sinks_)
        if (d.destination && d.merged_into && !here.contains(d.merged_into)) {
            d.merged_into = 0;
            freed.push_back(id);
        }
    index_merges();
    for (const SinkId id : freed) snapshot(sinks_[id], id, nullptr);
}

std::size_t Subscriptions::patterns_of(SinkId sink) const {
    std::lock_guard lk{mutex_};
    const auto it = sinks_.find(sink);
    return it == sinks_.end() ? 0 : it->second.subs.size();
}

std::vector<std::pair<SinkId, DestinationSpec>> Subscriptions::set_destinations(const std::vector<DestinationSpec>& list) {
    std::lock_guard lk{mutex_};
    std::vector<std::pair<SinkId, DestinationSpec>> out;
    std::set<SinkId> kept;
    for (const auto& spec : list) {
        if (!spec.enabled) continue;
        SinkId id = 0;
        for (const auto& [sid, s] : sinks_)
            if (s.destination && !kept.contains(sid) && s.spec == spec) {
                id = sid;
                break;
            }
        if (!id) {
            id = next_destination_++;
            Sink s;
            s.destination = true;
            s.spec        = spec;
            for (const auto& text : spec.patterns) {
                std::string why;
                // Validated with the settings; one this build can't use is skipped.
                if (auto sub = make_sub(text, spec.time_hz, why)) s.subs.push_back(std::move(*sub));
            }
            auto& placed = sinks_[id] = std::move(s);
            snapshot(placed, id, nullptr);
        }
        kept.insert(id);
        out.emplace_back(id, spec);
    }
    for (auto it = sinks_.begin(); it != sinks_.end();) {
        if (it->second.destination && !kept.contains(it->first)) it = sinks_.erase(it);
        else ++it;
    }
    index_merges();
    bump_generation();
    return out;
}

void Subscriptions::set_merges(const std::map<SinkId, SinkId>& merges) {
    std::lock_guard lk{mutex_};
    std::vector<SinkId> freed, joined;   // destinations; clients
    for (auto& [id, d] : sinks_) {
        if (!d.destination) continue;
        const auto m = merges.find(id);
        const SinkId into = m == merges.end() ? 0 : m->second;
        if (into == d.merged_into) continue;
        const SinkId was = d.merged_into;
        d.merged_into = into;
        if (into) {
            // Its client sends for it from now on: what waited goes with it.
            d.order.clear();
            d.waiting.clear();
            d.events.clear();
            joined.push_back(into);
        } else if (was) {
            freed.push_back(id);
        }
    }
    if (joined.empty() && freed.empty()) return;
    // A client with no subscriptions of its own is given a sink, which sends
    // for the destination (std::map: no iterator above is disturbed).
    for (const SinkId c : joined) sinks_.try_emplace(c);
    index_merges();
    for (const SinkId c : joined) snapshot(sinks_[c], c, nullptr);
    for (const SinkId id : freed) snapshot(sinks_[id], id, nullptr);
}

Subscriptions::Watched Subscriptions::watched() const {
    std::lock_guard lk{mutex_};
    Watched w;
    w.generation = generation_;
    std::set<std::string_view> seen;
    for (const auto& [id, s] : sinks_)
        for (const auto& sub : s.subs) {
            if (sub.time) w.time_hz = std::max(w.time_hz, clamp_hz(sub.hz));
            if (seen.insert(sub.text).second) w.patterns.push_back(sub.pattern);
        }
    return w;
}

bool Subscriptions::wanted(std::string_view address, ValueClass cls) const {
    std::lock_guard lk{mutex_};
    for (const auto& [id, s] : sinks_)
        for (const auto& sub : s.subs)
            if (reaches(sub, address, cls)) return true;
    return false;
}

void Subscriptions::offer(const std::vector<Reading>& readings, bool complete) {
    std::lock_guard lk{mutex_};
    if (complete) {
        ++offers_;
        known_order_.clear();
    }
    for (const auto& r : readings) {
        auto [it, made] = known_.try_emplace(r.address);
        Known& k = it->second;
        if (made && !complete) known_order_.push_back(r.address);
        if (complete) {
            k.seen = offers_;
            known_order_.push_back(r.address);
        }
        if (r.unread) continue;   // couldn't be read this time: what is known stands
        const bool changed = made || k.present != r.value.has_value() || (r.value && !same(k.arg, *r.value)) ||
                             k.cls != r.cls || k.boolean != r.boolean;
        k.cls     = r.cls;
        k.boolean = r.boolean;
        k.present = r.value.has_value();
        if (r.value) k.arg = *r.value;
        if (!changed || !r.value) continue;
        for (auto& [id, s] : sinks_) {
            if (s.destination && s.merged_into) continue;   // its client sends it
            const int hz = reach(s, id, r.address, r.cls);
            if (hz >= 0) queue(s, r.address, hz);
        }
    }
    if (complete) std::erase_if(known_, [&](const auto& e) { return e.second.seen != offers_; });
}

void Subscriptions::event(const Message& m) {
    std::lock_guard lk{mutex_};
    for (auto& [id, s] : sinks_) {
        if (s.destination && s.merged_into) continue;
        const auto reaches_it = [&](const Sink& k) {
            return std::any_of(k.subs.begin(), k.subs.end(), [&](const Sub& x) { return event_reaches(x, m.address); });
        };
        bool wants = reaches_it(s);
        if (!wants && !s.destination)
            if (const auto mg = merged_.find(id); mg != merged_.end())
                for (const SinkId did : mg->second)
                    if (const auto d = sinks_.find(did); d != sinks_.end() && reaches_it(d->second)) {
                        wants = true;
                        break;
                    }
        if (!wants) continue;
        // A changed message says nothing more the second time it waits.
        if (m.args.empty() && std::any_of(s.events.begin(), s.events.end(), [&](const Message& e) {
                return e.address == m.address && e.args.empty();
            }))
            continue;
        if (s.events.size() >= kMaxEvents) {
            s.events.pop_front();
            if (counters_) ++counters_->events_dropped;
        }
        s.events.push_back(m);
    }
}

std::vector<SinkId> Subscriptions::sinks() const {
    std::lock_guard lk{mutex_};
    std::vector<SinkId> out;
    out.reserve(sinks_.size());
    for (const auto& [id, s] : sinks_) out.push_back(id);
    return out;
}

std::vector<std::string> Subscriptions::take(SinkId sink, Clock::time_point now, const SinkOptions& options) {
    std::lock_guard lk{mutex_};
    const auto found = sinks_.find(sink);
    if (found == sinks_.end()) return {};
    Sink& s = found->second;
    if (s.destination && s.merged_into) return {};

    // A client's own choice; else a destination merged into it decides.
    bool tf = false, bundles = false, udp = true;
    if (s.destination) {
        tf      = s.spec.tf;
        bundles = s.spec.bundles;
    } else {
        const Sink* merged = nullptr;
        if (const auto mg = merged_.find(sink); mg != merged_.end() && !mg->second.empty())
            if (const auto d = sinks_.find(mg->second.front()); d != sinks_.end()) merged = &d->second;
        tf      = options.tf.value_or(merged ? merged->spec.tf : false);
        bundles = options.bundles.value_or(merged ? merged->spec.bundles : false);
        udp     = options.udp;
    }

    // The budget: refilled at the rate, banking at most a quarter second's.
    const double bank = bytes_per_second_ * kBudgetBankSeconds;
    if (s.refilled == Clock::time_point{}) {
        s.tokens = bank;
    } else {
        const double dt = std::chrono::duration<double>(now - s.refilled).count();
        s.tokens = std::min(bank, s.tokens + std::max(0.0, dt) * bytes_per_second_);
    }
    s.refilled = now;

    std::vector<std::string> messages;
    const auto add = [&](const Message& m) {
        std::string bytes = liveplay::osc::encode(m);
        if (udp && bytes.size() > kMaxUdpReply) {
            // Too big for one datagram: never sent over UDP (ask over TCP).
            if (counters_) ++counters_->push_dropped;
            return;
        }
        s.tokens -= static_cast<double>(bytes.size());
        messages.push_back(std::move(bytes));
        ++s.pushed;
        if (counters_) ++counters_->pushed;
    };
    const auto room = [&] { return s.tokens > 0; };

    while (!s.events.empty() && room()) {
        add(s.events.front());
        s.events.pop_front();
    }

    // State first, then time values whose rate is due.
    std::deque<std::string> kept;
    std::vector<std::string> time;
    for (auto& address : s.order) {
        const auto w = s.waiting.find(address);
        if (w == s.waiting.end()) continue;
        if (w->second != 0) {
            time.push_back(std::move(address));
            continue;
        }
        if (!room()) {
            kept.push_back(std::move(address));
            continue;
        }
        const auto k = known_.find(w->first);
        if (k != known_.end() && k->second.present)
            add(message_for(w->first, k->second.arg, k->second.boolean, tf));
        s.waiting.erase(w);
    }
    std::set<int> sent_rates;
    for (auto& address : time) {
        const auto w = s.waiting.find(address);
        if (w == s.waiting.end()) continue;
        const int hz = w->second;
        const auto due = s.due.find(hz);
        if (!room() || (due != s.due.end() && now < due->second)) {
            kept.push_back(std::move(address));
            continue;
        }
        const auto k = known_.find(w->first);
        if (k != known_.end() && k->second.present) {
            add(message_for(w->first, k->second.arg, k->second.boolean, tf));
            sent_rates.insert(hz);
        }
        s.waiting.erase(w);
    }
    // Each rate keeps its own beat: the next send one period on from the
    // last one due, unless that is already more than a period ago.
    for (const int hz : sent_rates) {
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / hz));
        auto& due = s.due[hz];
        due = due == Clock::time_point{} || now - due > period ? now + period : due + period;
    }
    s.order = std::move(kept);

    if (!bundles || messages.size() < 2) return messages;
    return bundled(std::move(messages));
}

std::optional<Subscriptions::SinkStatus> Subscriptions::status(SinkId sink) const {
    std::lock_guard lk{mutex_};
    const auto it = sinks_.find(sink);
    if (it == sinks_.end()) return std::nullopt;
    return SinkStatus{it->second.subs.size(), it->second.order.size() + it->second.events.size(), it->second.pushed,
                      it->second.merged_into};
}

std::size_t Subscriptions::known() const {
    std::lock_guard lk{mutex_};
    return known_.size();
}

} // namespace liveplay::plugins::osc

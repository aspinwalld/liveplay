// =============================================================================
// plugins/osc/space.cpp — see space.hpp
// =============================================================================
#include "space.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

// A run of digits as an int; nullopt for anything else, or one too big.
std::optional<int> whole(std::string_view s) {
    if (s.empty() || !std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    int v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

std::string str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

int integer(const json& j, const char* key, int fallback) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const double v = it->get<double>();
    if (!std::isfinite(v) || v < -2147483648.0 || v > 2147483647.0) return fallback;
    return static_cast<int>(v);
}

bool flag(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() && it->get<bool>();
}

std::string substitute(const Address& a, const std::vector<std::pair<std::string, std::string>>& bound) {
    std::string out;
    for (const auto& p : a.parts) {
        out += '/';
        if (!p.placeholder) {
            out += p.text;
            continue;
        }
        for (const auto& [name, v] : bound)
            if (name == p.text) {
                out += v;
                break;
            }
    }
    return out;
}

} // namespace

std::string Target::value(std::string_view placeholder) const {
    for (const auto& [name, v] : bound)
        if (name == placeholder) return v;
    return {};
}

Target literal_target(const AddressMap::Match& m) {
    Target t;
    t.bound = m.bound;
    if (const auto v = m.value("<cue>"); !v.empty()) t.label = "cue " + v;
    else if (const auto u = m.value("<uuid>"); !u.empty()) t.label = "cue " + u;
    else if (const auto pc = m.value("<p.c>"); !pc.empty()) t.label = "cart " + pc;
    else if (const auto p = m.value("<p>"); !p.empty()) t.label = "cart " + p + "." + m.value("<c>");
    else if (const auto s = m.value("<slot>"); !s.empty()) t.label = "cart slot " + s;
    else if (const auto b = m.value("<bus>"); !b.empty()) t.label = "bus " + b;
    else if (const auto id = m.value("<id>"); !id.empty()) t.label = "bus " + id;
    return t;
}

std::string current_cue(const json& summary) {
    const auto playing = summary.find("playing");
    if (playing == summary.end() || !playing->is_array()) return {};
    struct On {
        std::string uuid, transport;
        long long   seq = 0;
    };
    std::vector<On> on;
    for (const auto& p : *playing) {
        if (!p.is_object()) continue;
        On e{str(p, "itemUuid"), str(p, "transport"), 0};
        if (const auto s = p.find("triggerSeq"); s != p.end() && s->is_number_integer()) e.seq = s->get<long long>();
        if (!e.uuid.empty()) on.push_back(std::move(e));
    }
    // The order Stop Current uses: fired last first (ProjectState::stop_current_cue).
    std::stable_sort(on.begin(), on.end(), [](const On& a, const On& b) { return a.seq > b.seq; });
    for (const auto& e : on)
        if (e.transport == "playing" || e.transport == "fading_in") return e.uuid;
    for (const auto& e : on)
        if (e.transport == "paused") return e.uuid;
    return {};
}

const json* Show::read(const char* path, const char* what, Cached& slot, std::string& why) {
    if (!slot.tried) {
        slot.tried = true;
        const ApiResponse r = api_.request("GET", path);
        if (r.status == 200) {
            slot.body = r.body;
        } else {
            // Remembered, so a pattern over many targets asks once, not each time.
            slot.error = r.status ? std::format("LivePlay answered HTTP {} when asked for {}", r.status, what)
                                  : std::format("LivePlay didn't answer when asked for {} ({})", what, r.error);
        }
    }
    if (!slot.body) {
        why = slot.error;
        return nullptr;
    }
    return &*slot.body;
}

const json* Show::summary(std::string& why) { return read("/api/state/summary", "its state", summary_, why); }

std::optional<int> Show::display_start(std::string& why) {
    const json* h = read("/api/project/header", "the show's settings", header_, why);
    if (!h) return std::nullopt;
    const auto s = h->find("settings");
    if (s == h->end() || !s->is_object()) return 0;
    // As the desktop reads it (utils/indexDisplay.ts): a number, whole, at least 0.
    const auto v = s->find("indexDisplayStart");
    if (v == s->end() || !v->is_number()) return 0;
    const double d = v->get<double>();
    if (!std::isfinite(d) || d < 0) return 0;
    return static_cast<int>(std::min(std::trunc(d), 1'000'000.0));
}

const std::vector<CueInfo>* Show::cues(std::string& why) {
    if (cues_) return &*cues_;
    std::vector<CueInfo> out;
    std::vector<int> path;
    std::size_t base = 0;   // the page's first top-level index
    const auto walk = [&](auto&& self, const json& items) -> void {
        if (!items.is_array()) return;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const json& it = items[i];
            path.push_back(static_cast<int>(path.empty() ? base + i : i));
            if (it.is_object()) {
                const std::string uuid = str(it, "uuid");
                const std::string type = str(it, "type");
                if (!uuid.empty()) out.push_back({uuid, path, type});
                if (type == "group")
                    if (const auto c = it.find("children"); c != it.end()) self(self, *c);
            }
            path.pop_back();
        }
    };
    // Paged as the API serves it: a show of any length, 1000 items a request.
    int offset = 0;
    for (int guard = 0; guard < 10'000; ++guard) {
        const ApiResponse r =
            api_.request("GET", std::format("/api/project/items?offset={}&limit=1000", offset));
        if (r.status != 200 || !r.body.is_object()) {
            why = r.status ? std::format("LivePlay answered HTTP {} when asked for the playlist", r.status)
                           : std::format("LivePlay didn't answer when asked for the playlist ({})", r.error);
            return nullptr;
        }
        const json items = r.body.value("items", json::array());
        const int total = integer(r.body, "total", 0);
        base = static_cast<std::size_t>(offset);
        walk(walk, items);
        const int got = items.is_array() ? static_cast<int>(items.size()) : 0;
        offset += got;
        if (got == 0 || offset >= total) break;
    }
    cues_ = std::move(out);
    return &*cues_;
}

const std::vector<CartInfo>* Show::carts(std::string& why) {
    if (carts_) return &*carts_;
    const json* s = summary(why);
    if (!s) return nullptr;
    std::vector<CartInfo> out;
    if (const auto c = s->find("cart"); c != s->end() && c->is_array())
        for (const auto& e : *c) {
            if (!e.is_object()) continue;
            CartInfo ci;
            ci.slot      = integer(e, "slot", -1);
            ci.page      = integer(e, "page", -1);
            ci.position  = integer(e, "cart", -1);
            ci.item_uuid = str(e, "itemUuid");
            ci.tab       = str(e, "type") == "tab";
            if (ci.slot >= 0 && ci.page >= 0 && ci.position >= 0) out.push_back(std::move(ci));
        }
    carts_ = std::move(out);
    return &*carts_;
}

const std::vector<BusInfo>* Show::buses(std::string& why) {
    if (buses_) return &*buses_;
    const json* s = summary(why);
    if (!s) return nullptr;
    std::vector<BusInfo> out;
    if (const auto b = s->find("buses"); b != s->end() && b->is_array())
        for (const auto& e : *b) {
            if (!e.is_object()) continue;
            BusInfo bi;
            bi.id = str(e, "id");
            if (const auto n = e.find("number"); n != e.end() && n->is_number_integer()) bi.number = n->get<int>();
            bi.master     = flag(e, "master");
            bi.preview    = flag(e, "preview");
            bi.order      = integer(e, "order", 0);
            bi.mono_check = flag(e, "monoCheck");
            if (!bi.id.empty()) out.push_back(std::move(bi));
        }
    std::stable_sort(out.begin(), out.end(), [](const BusInfo& a, const BusInfo& b) { return a.order < b.order; });
    buses_ = std::move(out);
    return &*buses_;
}

const std::vector<PageInfo>* Show::pages(std::string& why) {
    if (pages_) return &*pages_;
    const json* t = read("/api/project/tabs", "the cart pages", tabs_, why);
    if (!t) return nullptr;
    int default_size = 16;
    if (const auto l = t->find("limits"); l != t->end() && l->is_object())
        default_size = integer(*l, "defaultCartsPerPage", 16);
    std::vector<PageInfo> out;
    if (const auto p = t->find("cartPages"); p != t->end() && p->is_array())
        for (const auto& e : *p)
            if (e.is_object()) out.push_back({integer(e, "slotBase", 0), integer(e, "size", default_size)});
    // A show without pages has the one default page (show_tabs.hpp).
    if (out.empty()) out.push_back({0, default_size});
    pages_ = std::move(out);
    return &*pages_;
}

std::string Show::number_of(const std::vector<int>& index, int start) const {
    std::string out;
    for (const int k : index) {
        if (!out.empty()) out += '.';
        out += std::to_string(k + start);
    }
    return out;
}

std::optional<std::vector<int>> Show::cue_index(std::string_view number, std::string& why) {
    const auto start = display_start(why);
    if (!start) return std::nullopt;
    std::vector<int> index;
    std::size_t from = 0;
    while (true) {
        const auto dot = number.find('.', from);
        const auto part = number.substr(from, dot == std::string_view::npos ? std::string_view::npos : dot - from);
        const auto v = whole(part);
        if (!v || *v - *start < 0) {
            why = *start > 0 && v ? std::format("there is no cue {}: this show numbers its cues from {}", number, *start)
                                  : std::format("there is no cue {}", number);
            return std::nullopt;
        }
        index.push_back(*v - *start);
        if (dot == std::string_view::npos) break;
        from = dot + 1;
    }
    return index;
}

std::optional<std::string> Show::cue_uuid(std::string_view spelled, std::string& why) {
    if (spelled == "selected" || spelled == "next" || spelled == "current") {
        const json* s = summary(why);
        if (!s) return std::nullopt;
        std::string uuid;
        if (spelled == "current") {
            uuid = current_cue(*s);
            if (uuid.empty()) why = "nothing is playing";
        } else {
            const auto it = s->find(spelled == "selected" ? "selection" : "next");
            if (it != s->end() && it->is_object()) uuid = str(*it, "itemUuid");
            if (uuid.empty()) why = spelled == "selected" ? "nothing is selected" : "nothing is up next";
        }
        if (uuid.empty()) return std::nullopt;
        return uuid;
    }
    const auto index = cue_index(spelled, why);
    if (!index) return std::nullopt;
    const auto* list = cues(why);
    if (!list) return std::nullopt;
    for (const auto& c : *list)
        if (c.index == *index) return c.uuid;
    why = std::format("there is no cue {}", spelled);
    return std::nullopt;
}

std::optional<int> Show::cart_slot(const Target& t, std::string& why) {
    if (t.slot) return t.slot;
    if (const auto s = t.value("<slot>"); !s.empty()) {
        const auto v = whole(s);
        if (!v) {
            why = std::format("there is no cart slot {}", s);
            return std::nullopt;
        }
        return v;
    }
    std::string p_text = t.value("<p>"), c_text = t.value("<c>");
    if (const auto pc = t.value("<p.c>"); !pc.empty()) {
        const auto dot = pc.find('.');
        p_text = pc.substr(0, dot);
        c_text = dot == std::string::npos ? std::string{} : pc.substr(dot + 1);
    }
    const auto p = whole(p_text), c = whole(c_text);
    const auto* list = pages(why);
    if (!list) return std::nullopt;
    if (!p || *p < 1 || *p > static_cast<int>(list->size())) {
        why = std::format("there is no cart page {} (this show has {})", p_text, list->size());
        return std::nullopt;
    }
    const PageInfo& page = (*list)[static_cast<std::size_t>(*p - 1)];
    if (!c || *c < 1 || *c > page.size) {
        why = std::format("cart page {} has {} carts; there is no cart {}", *p, page.size, c_text);
        return std::nullopt;
    }
    return page.slot_base + *c - 1;
}

std::optional<std::string> Show::cart_item(int slot, std::string_view label, std::string& why) {
    const auto* list = carts(why);
    if (!list) return std::nullopt;
    for (const auto& c : *list) {
        if (c.slot != slot) continue;
        if (c.tab) {
            why = std::format("{} plays a whole playlist tab, not one cue", label);
            return std::nullopt;
        }
        return c.item_uuid;
    }
    why = std::format("{} is empty", label);
    return std::nullopt;
}

std::optional<std::string> Show::bus_id(std::string_view spelled, std::string& why) {
    const auto* list = buses(why);
    if (!list) return std::nullopt;
    if (spelled == "master" || spelled == "preview") {
        for (const auto& b : *list)
            if (spelled == "master" ? b.master : b.preview) return b.id;
        why = std::format("no bus holds the {} role", spelled);
        return std::nullopt;
    }
    const auto n = whole(spelled);
    if (n)
        for (const auto& b : *list)
            if (b.number == *n) return b.id;
    why = std::format("there is no bus {}", spelled);
    return std::nullopt;
}

std::optional<std::vector<std::pair<std::string, Target>>> Show::concrete(const Address& a, std::string& why) {
    std::vector<std::pair<std::string, Target>> out;
    const auto add = [&](std::vector<std::pair<std::string, std::string>> bound, Target t) {
        t.bound = std::move(bound);
        std::string addr = substitute(a, t.bound);
        out.emplace_back(std::move(addr), std::move(t));
    };
    if (a.has("<cue>")) {
        const auto start = display_start(why);
        const auto* list = start ? cues(why) : nullptr;
        const json* s = list ? summary(why) : nullptr;
        if (!s) return std::nullopt;
        for (const auto& c : *list) {
            const std::string n = number_of(c.index, *start);
            Target t;
            t.label = "cue " + n;
            t.item_uuid = c.uuid;
            add({{"<cue>", n}}, std::move(t));
        }
        for (const char* word : {"selected", "next", "current"}) {
            std::string ignored;
            if (const auto uuid = cue_uuid(word, ignored)) {
                Target t;
                t.label = std::string{"cue "} + word;
                t.item_uuid = *uuid;
                add({{"<cue>", word}}, std::move(t));
            }
        }
    } else if (a.has("<uuid>")) {
        const auto* list = cues(why);
        if (!list) return std::nullopt;
        for (const auto& c : *list) {
            Target t;
            t.label = "cue " + c.uuid;
            t.item_uuid = c.uuid;
            add({{"<uuid>", c.uuid}}, std::move(t));
        }
    } else if (a.has("<p.c>") || a.has("<p>") || a.has("<slot>")) {
        const auto* list = carts(why);
        if (!list) return std::nullopt;
        for (const auto& c : *list) {
            const std::string p = std::to_string(c.page + 1), pos = std::to_string(c.position + 1);
            Target t;
            t.slot = c.slot;
            if (!c.tab) t.item_uuid = c.item_uuid;
            if (a.has("<slot>")) {
                t.label = "cart slot " + std::to_string(c.slot);
                add({{"<slot>", std::to_string(c.slot)}}, std::move(t));
            } else if (a.has("<p.c>")) {
                t.label = "cart " + p + "." + pos;
                add({{"<p.c>", p + "." + pos}}, std::move(t));
            } else {
                t.label = "cart " + p + "." + pos;
                add({{"<p>", p}, {"<c>", pos}}, std::move(t));
            }
        }
    } else if (a.has("<bus>") || a.has("<id>")) {
        const auto* list = buses(why);
        if (!list) return std::nullopt;
        for (const auto& b : *list) {
            const auto one = [&](const std::string& spelled) {
                Target t;
                t.label = "bus " + spelled;
                t.bus_id = b.id;
                add({{a.has("<bus>") ? "<bus>" : "<id>", spelled}}, std::move(t));
            };
            if (a.has("<id>")) {
                one(b.id);
                continue;
            }
            if (b.number) one(std::to_string(*b.number));
            if (b.master) one("master");
            if (b.preview) one("preview");
        }
    } else if (std::none_of(a.parts.begin(), a.parts.end(), [](const Part& p) { return p.placeholder; })) {
        out.emplace_back(a.address, Target{});
    } else {
        why = std::format("a pattern can't reach {} yet", a.address);
        return std::nullopt;
    }
    return out;
}

} // namespace liveplay::plugins::osc

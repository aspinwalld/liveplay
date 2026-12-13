// =============================================================================
// plugins/osc/space.cpp — see space.hpp
// =============================================================================
#include "space.hpp"

#include "values.hpp"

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
    else if (const auto o = m.value("<out>"); !o.empty()) t.label = "output " + o;
    else if (const auto k = m.value("<key>"); !k.empty()) t.label = "setting " + k;
    if (const auto d = m.value("<dest>"); !d.empty()) t.label += " send to bus " + d;
    if (const auto n = m.value("<band>"); !n.empty()) t.label += " EQ band " + n;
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

const Document* Show::document(std::string& why) {
    if (!document_ && document_error_.empty()) {
        document_ = state_ ? state_->document(document_error_) : read_document(api_, document_error_);
        if (!document_ && document_error_.empty()) document_error_ = "LivePlay's show couldn't be read";
    }
    if (!document_) {
        why = document_error_;
        return nullptr;
    }
    return document_.get();
}

const json* Show::get(const std::string& path, std::string_view what, std::string& why) {
    auto it = reads_.find(path);
    if (it == reads_.end()) {
        it = reads_.emplace(path, Cached{}).first;
        Cached& slot = it->second;
        slot.tried = true;
        const ApiResponse r = api_.request("GET", path);
        if (r.status == 200) {
            slot.body = std::make_shared<const json>(r.body);
        } else {
            // Remembered, so a pattern over many targets asks once, not each time.
            slot.error = r.status ? std::format("LivePlay answered HTTP {} when asked for {}", r.status, what)
                                  : std::format("LivePlay didn't answer when asked for {} ({})", what, r.error);
        }
    }
    if (!it->second.body) {
        why = it->second.error;
        return nullptr;
    }
    return it->second.body.get();
}

void Show::seed(const std::string& path, std::shared_ptr<const json> body) {
    if (!body) return;
    reads_[path] = Cached{true, std::move(body), {}};
}

std::vector<std::pair<std::string, std::shared_ptr<const json>>> Show::answered() const {
    std::vector<std::pair<std::string, std::shared_ptr<const json>>> out;
    for (const auto& [path, c] : reads_)
        if (c.body) out.emplace_back(path, c.body);
    return out;
}

const json* Show::summary(std::string& why) { return get("/api/state/summary", "its state", why); }

std::optional<Advance> Show::advance() {
    if (!state_) return std::nullopt;
    return state_->advance();
}

void Show::forget() {
    document_.reset();
    document_error_.clear();
    reads_.clear();
    carts_.reset();
    buses_.reset();
    pages_.reset();
}

std::optional<int> Show::display_start(std::string& why) {
    const Document* d = document(why);
    if (!d) return std::nullopt;
    return d->display_start;
}

const std::vector<CueInfo>* Show::cues(std::string& why) {
    const Document* d = document(why);
    return d ? &d->cues : nullptr;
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
            ci.entry     = &e;
            if (ci.slot >= 0 && ci.page >= 0 && ci.position >= 0) out.push_back(std::move(ci));
        }
    carts_ = std::move(out);
    return &*carts_;
}

const std::vector<BusInfo>* Show::buses(std::string& why) {
    if (buses_) return &*buses_;
    const json* list = get("/api/buses", "the buses", why);
    if (!list) return nullptr;
    std::vector<BusInfo> out;
    if (list->is_array())
        for (const auto& e : *list) {
            if (!e.is_object()) continue;
            BusInfo bi;
            bi.id = str(e, "id");
            if (const auto n = e.find("number"); n != e.end() && n->is_number_integer()) bi.number = n->get<int>();
            bi.master     = flag(e, "master");
            bi.preview    = flag(e, "preview");
            bi.order      = integer(e, "order", 0);
            bi.mono_check = flag(e, "monoCheck");
            bi.body       = &e;
            if (!bi.id.empty()) out.push_back(std::move(bi));
        }
    std::stable_sort(out.begin(), out.end(), [](const BusInfo& a, const BusInfo& b) { return a.order < b.order; });
    buses_ = std::move(out);
    return &*buses_;
}

const std::vector<PageInfo>* Show::pages(std::string& why) {
    if (pages_) return &*pages_;
    const json* t = get("/api/project/tabs", "the cart pages", why);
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

std::optional<std::string> Show::number_of(const std::vector<int>& index, std::string& why) {
    const auto start = display_start(why);
    if (!start) return std::nullopt;
    return cue_number(index, *start);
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

const BusInfo* Show::bus(std::string_view id, std::string& why) {
    const auto* list = buses(why);
    if (!list) return nullptr;
    for (const auto& b : *list)
        if (b.id == id) return &b;
    why = std::format("there is no bus {}", id);
    return nullptr;
}

const json* on_air(const json& summary, std::string_view uuid) {
    const auto playing = summary.find("playing");
    if (playing == summary.end() || !playing->is_array()) return nullptr;
    for (const auto& p : *playing)
        if (p.is_object() && str(p, "itemUuid") == uuid) return &p;
    return nullptr;
}

std::optional<std::vector<std::pair<std::string, Target>>> Show::concrete(const Address& a, std::string& why) {
    // Every placeholder must be one this enumerates.
    for (const auto& p : a.parts)
        if (p.placeholder && p.text != "<cue>" && p.text != "<uuid>" && p.text != "<p.c>" && p.text != "<p>" &&
            p.text != "<c>" && p.text != "<slot>" && p.text != "<bus>" && p.text != "<id>" && p.text != "<dest>" &&
            p.text != "<band>" && p.text != "<out>" && p.text != "<key>") {
            why = std::format("a pattern can't reach {} yet", a.address);
            return std::nullopt;
        }

    // What the address is about: a cue, a cart, a bus, an output, a setting.
    std::vector<Target> subjects;
    const auto one = [&](Target t, std::vector<std::pair<std::string, std::string>> bound) {
        t.bound = std::move(bound);
        subjects.push_back(std::move(t));
    };
    if (a.has("<cue>")) {
        const auto start = display_start(why);
        const auto* list = start ? cues(why) : nullptr;
        const json* s = list ? summary(why) : nullptr;
        if (!s) return std::nullopt;
        for (const auto& c : *list) {
            const std::string n = cue_number(c.index, *start);
            Target t;
            t.label = "cue " + n;
            t.item_uuid = c.uuid;
            one(std::move(t), {{"<cue>", n}});
        }
        for (const char* word : {"selected", "next", "current"}) {
            std::string ignored;
            if (const auto uuid = cue_uuid(word, ignored)) {
                Target t;
                t.label = std::string{"cue "} + word;
                t.item_uuid = *uuid;
                one(std::move(t), {{"<cue>", word}});
            }
        }
    } else if (a.has("<uuid>")) {
        const auto* list = cues(why);
        if (!list) return std::nullopt;
        for (const auto& c : *list) {
            Target t;
            t.label = "cue " + c.uuid;
            t.item_uuid = c.uuid;
            one(std::move(t), {{"<uuid>", c.uuid}});
        }
    } else if (a.has("<p.c>") || a.has("<p>") || a.has("<slot>")) {
        const auto* list = carts(why);
        if (!list) return std::nullopt;
        const auto cart = [&](int slot, int page, int position, const CartInfo* bound) {
            const std::string p = std::to_string(page + 1), pos = std::to_string(position + 1);
            Target t;
            t.slot = slot;
            if (bound && !bound->tab) t.item_uuid = bound->item_uuid;
            if (a.has("<slot>")) {
                t.label = "cart slot " + std::to_string(slot);
                one(std::move(t), {{"<slot>", std::to_string(slot)}});
            } else {
                t.label = "cart " + p + "." + pos;
                if (a.has("<p.c>")) one(std::move(t), {{"<p.c>", p + "." + pos}});
                else one(std::move(t), {{"<p>", p}, {"<c>", pos}});
            }
        };
        if (a.kind == Kind::leaf) {
            // A leaf reads every cart on the wall, an empty one too.
            const auto* wall = pages(why);
            if (!wall) return std::nullopt;
            for (std::size_t p = 0; p < wall->size(); ++p)
                for (int k = 0; k < (*wall)[p].size; ++k) {
                    const int slot = (*wall)[p].slot_base + k;
                    const auto it = std::find_if(list->begin(), list->end(),
                                                 [&](const CartInfo& c) { return c.slot == slot; });
                    cart(slot, static_cast<int>(p), k, it == list->end() ? nullptr : &*it);
                }
        } else {
            // A command reaches the bound ones: an empty cart has nothing to do.
            for (const auto& c : *list) cart(c.slot, c.page, c.position, &c);
        }
    } else if (a.has("<bus>") || a.has("<id>")) {
        const auto* list = buses(why);
        if (!list) return std::nullopt;
        for (const auto& b : *list) {
            const auto spelled = [&](const std::string& name) {
                Target t;
                t.label = "bus " + name;
                t.bus_id = b.id;
                one(std::move(t), {{a.has("<bus>") ? "<bus>" : "<id>", name}});
            };
            if (a.has("<id>")) {
                spelled(b.id);
                continue;
            }
            if (b.number) spelled(std::to_string(*b.number));
            if (b.master) spelled("master");
            if (b.preview) spelled("preview");
        }
    } else if (a.has("<out>")) {
        const json* s = summary(why);
        if (!s) return std::nullopt;
        int outputs = 0;
        if (const auto server = s->find("server"); server != s->end() && server->is_object())
            outputs = std::clamp(integer(*server, "masterChannels", 0), 0, 1024);
        for (int o = 1; o <= outputs; ++o) {
            Target t;
            t.label = "output " + std::to_string(o);
            one(std::move(t), {{"<out>", std::to_string(o)}});
        }
    } else if (a.has("<key>")) {
        for (const auto& setting : AddressMap::embedded().settings()) {
            Target t;
            t.label = "setting " + setting.key;
            one(std::move(t), {{"<key>", setting.key}});
        }
    } else if (std::none_of(a.parts.begin(), a.parts.end(), [](const Part& p) { return p.placeholder; })) {
        subjects.emplace_back();
    } else {
        why = std::format("a pattern can't reach {} yet", a.address);
        return std::nullopt;
    }

    // Within a bus: the sends it has, and its EQ bands.
    if (a.has("<dest>") || a.has("<band>")) {
        const auto* list = buses(why);
        if (!list) return std::nullopt;
        std::vector<Target> within;
        for (const auto& t : subjects) {
            const BusInfo* b = bus(t.bus_id, why);
            if (!b || !b->body) return std::nullopt;
            if (a.has("<dest>")) {
                const auto sends = b->body->find("sends");
                if (sends == b->body->end() || !sends->is_array()) continue;
                for (const auto& snd : *sends) {
                    const std::string id = str(snd, "id");
                    const auto dest = std::find_if(list->begin(), list->end(), [&](const BusInfo& d) { return d.id == id; });
                    if (dest == list->end()) continue;
                    std::vector<std::string> names;
                    if (dest->number) names.push_back(std::to_string(*dest->number));
                    if (dest->master) names.emplace_back("master");
                    if (dest->preview) names.emplace_back("preview");
                    for (const auto& n : names) {
                        Target d = t;
                        d.dest_id = id;
                        d.label   = std::format("{} send to bus {}", t.label, n);
                        d.bound.emplace_back("<dest>", n);
                        within.push_back(std::move(d));
                    }
                }
            } else {
                std::size_t bands = 0;
                if (const auto dsp = b->body->find("dsp"); dsp != b->body->end() && dsp->is_object())
                    if (const auto eq = dsp->find("eq"); eq != dsp->end() && eq->is_array()) bands = eq->size();
                for (std::size_t k = 1; k <= bands; ++k) {
                    Target d = t;
                    d.label = std::format("{} EQ band {}", t.label, k);
                    d.bound.emplace_back("<band>", std::to_string(k));
                    within.push_back(std::move(d));
                }
            }
        }
        subjects = std::move(within);
    }

    std::vector<std::pair<std::string, Target>> out;
    out.reserve(subjects.size());
    for (auto& t : subjects) {
        t.address = substitute(a, t.bound);
        std::string addr = t.address;
        out.emplace_back(std::move(addr), std::move(t));
    }
    return out;
}

} // namespace liveplay::plugins::osc

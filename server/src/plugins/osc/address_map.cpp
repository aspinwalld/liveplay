// =============================================================================
// plugins/osc/address_map.cpp — see address_map.hpp
// =============================================================================
#include "address_map.hpp"

#include "liveplay/osc/pattern.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <stdexcept>

namespace liveplay::plugins::osc {

// The bytes of docs-site/public/api/osc.json, compiled in (CMakeLists.txt
// writes osc_map_data.cpp from it).
extern const unsigned char kOscMapJson[];
extern const std::size_t   kOscMapJsonSize;

namespace {

using json = nlohmann::json;

[[noreturn]] void bad(const std::string& what) { throw std::runtime_error("osc.json: " + what); }

Kind kind_of(const std::string& s, const std::string& where) {
    if (s == "leaf") return Kind::leaf;
    if (s == "trigger") return Kind::trigger;
    if (s == "value") return Kind::value;
    if (s == "query") return Kind::query;
    if (s == "session") return Kind::session;
    if (s == "tunnel") return Kind::tunnel;
    if (s == "out") return Kind::out;
    bad(where + " has kind \"" + s + "\", which this build doesn't know");
}

std::string text_of(const json& e, const char* key, const std::string& where, bool required) {
    const auto it = e.find(key);
    if (it == e.end()) {
        if (required) bad(where + " has no \"" + key + "\"");
        return {};
    }
    if (!it->is_string()) bad(where + "'s \"" + key + "\" is not a string");
    return it->get<std::string>();
}

bool http_method(std::string_view m) {
    return m == "GET" || m == "POST" || m == "PUT" || m == "PATCH" || m == "DELETE";
}

// A pattern's parts as Pattern::compile reads them: text, or "//" (any number
// of whole parts). nullopt for a pattern that is no pattern.
struct Seg {
    bool        any = false;
    std::string text;
};
std::optional<std::vector<Seg>> pattern_segments(std::string_view p) {
    if (p.empty() || p[0] != '/') return std::nullopt;
    std::vector<Seg> out;
    std::size_t k = 0;
    while (k < p.size()) {
        if (k + 1 < p.size() && p[k + 1] == '/') {
            if (out.empty() || !out.back().any) out.push_back({true, {}});
            k += 1;
            while (k + 1 < p.size() && p[k + 1] == '/') ++k;
            if (k + 1 == p.size()) break;
            continue;
        }
        const auto next = p.find('/', k + 1);
        const auto text = p.substr(k + 1, next == std::string_view::npos ? std::string_view::npos : next - k - 1);
        if (text.empty()) return std::nullopt;
        out.push_back({false, std::string{text}});
        if (out.size() > liveplay::osc::kMaxPatternParts) return std::nullopt;
        if (next == std::string_view::npos) break;
        k = next;
    }
    return out;
}

} // namespace

std::string_view kind_name(Kind k) {
    switch (k) {
        case Kind::leaf: return "leaf";
        case Kind::trigger: return "trigger";
        case Kind::value: return "value";
        case Kind::query: return "query";
        case Kind::session: return "session";
        case Kind::tunnel: return "tunnel";
        case Kind::out: return "out";
    }
    return "?";
}

const std::string& Address::verb() const {
    static const std::string none;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it)
        if (!it->placeholder) return it->text;
    return none;
}

bool Address::has(std::string_view placeholder) const {
    return std::any_of(parts.begin(), parts.end(),
                       [&](const Part& p) { return p.placeholder && p.text == placeholder; });
}

bool split_address(std::string_view address, std::vector<std::string_view>& parts) {
    parts.clear();
    if (address.empty() || address[0] != '/') return false;
    std::size_t start = 1;
    while (true) {
        const auto slash = address.find('/', start);
        const auto part = address.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part.empty()) return false;
        parts.push_back(part);
        if (parts.size() > liveplay::osc::kMaxPatternParts) return false;
        if (slash == std::string_view::npos) return true;
        start = slash + 1;
    }
}

std::string AddressMap::Match::value(std::string_view placeholder) const {
    for (const auto& [name, v] : bound)
        if (name == placeholder) return v;
    return {};
}

AddressMap AddressMap::parse(std::string_view text) {
    json j;
    try {
        j = json::parse(text);
    } catch (const std::exception& e) {
        bad(std::string{"not JSON: "} + e.what());
    }
    if (!j.is_object()) bad("not a JSON object");
    if (j.value("version", 0) != 1) bad("version must be 1");

    AddressMap m;

    // Placeholders: what one address part may be.
    const auto ph = j.find("placeholders");
    if (ph == j.end() || !ph->is_object()) bad("has no placeholders object");
    for (const auto& [name, p] : ph->items()) {
        if (!p.is_object()) bad("placeholder " + name + " is not an object");
        Placeholder x;
        x.name = name;
        x.rest = p.value("rest", false);
        const std::string pattern = text_of(p, "pattern", "placeholder " + name, true);
        if (x.rest) {
            // A rest placeholder spans parts; only "anything" is supported.
            if (pattern != ".+") bad("placeholder " + name + " spans parts and must be \".+\"");
        } else {
            try {
                x.re = std::regex{"(?:" + pattern + ")", std::regex::ECMAScript | std::regex::optimize};
            } catch (const std::regex_error& e) {
                bad("placeholder " + name + " has a pattern this build can't read: " + e.what());
            }
        }
        m.placeholders_.push_back(std::move(x));
    }

    const auto to_parts = [&](const std::string& address, const std::string& where) {
        std::vector<std::string_view> raw;
        if (!split_address(address, raw)) bad(where + " is not an address");
        std::vector<Part> out;
        for (std::size_t k = 0; k < raw.size(); ++k) {
            Part p;
            p.text = std::string{raw[k]};
            p.placeholder = p.text.size() > 2 && p.text.front() == '<' && p.text.back() == '>';
            if (p.placeholder) {
                const Placeholder* decl = m.placeholder(p.text);
                if (!decl) bad(where + " uses " + p.text + ", which is not declared");
                if (decl->rest && k + 1 != raw.size()) bad(where + ": " + p.text + " may only be the last part");
            }
            out.push_back(std::move(p));
        }
        return out;
    };

    // Mirrored forms: every address under a key also exists under each mirror.
    std::vector<std::pair<std::string, std::vector<std::string>>> forms;
    if (const auto f = j.find("forms"); f != j.end()) {
        if (!f->is_object()) bad("forms is not an object");
        for (const auto& [key, mirrors] : f->items()) {
            if (!mirrors.is_array()) bad("form " + key + " is not a list");
            std::vector<std::string> list;
            for (const auto& mm : mirrors) {
                if (!mm.is_string()) bad("form " + key + " has a mirror that is not a string");
                list.push_back(mm.get<std::string>());
            }
            forms.emplace_back(key, std::move(list));
        }
    }

    const auto list = j.find("addresses");
    if (list == j.end() || !list->is_array()) bad("has no addresses list");
    for (const auto& e : *list) {
        if (!e.is_object()) bad("an address entry is not an object");
        Address a;
        a.address   = text_of(e, "address", "an address entry", true);
        const std::string where = "address " + a.address;
        a.canonical = a.address;
        a.parts     = to_parts(a.address, where);
        a.kind      = kind_of(text_of(e, "kind", where, true), where);
        a.handler   = text_of(e, "handler", where, true);
        a.args      = text_of(e, "args", where, false);
        a.single    = e.value("single", false);
        a.writable  = e.value("writable", false);
        if (const auto p = e.find("params"); p != e.end()) {
            if (!p->is_object()) bad(where + "'s params is not an object");
            for (const auto& [k, t] : p->items()) {
                if (!t.is_string() || (t != "float" && t != "string"))
                    bad(where + "'s parameter " + k + " has a type this build doesn't know");
                a.params.emplace_back(k, t.get<std::string>());
            }
        }
        if (const auto c = e.find("covers"); c != e.end() && c->is_array())
            for (const auto& k : *c)
                if (k.is_string()) a.covers.push_back(k.get<std::string>());
        a.entry = e;

        std::vector<Address> mirrors;
        for (const auto& [key, ms] : forms) {
            if (a.address.rfind(key + "/", 0) != 0) continue;
            for (const auto& mirror : ms) {
                Address b = a;
                b.address = mirror + a.address.substr(key.size());
                b.parts   = to_parts(b.address, "address " + b.address);
                mirrors.push_back(std::move(b));
            }
        }
        m.addresses_.push_back(std::move(a));
        for (auto& b : mirrors) m.addresses_.push_back(std::move(b));
    }

    // The catalog's HTTP keys: the routes the tunnel may or may not reach.
    const auto catalog = j.find("catalog");
    if (catalog == j.end() || !catalog->is_object()) bad("has no catalog");
    std::set<std::string> acting;
    for (const auto& a : m.addresses_)
        if (is_command(a.kind)) acting.insert(a.covers.begin(), a.covers.end());
    for (const auto& [key, v] : catalog->items()) {
        const auto space = key.find(' ');
        if (space == std::string::npos || !http_method(std::string_view{key}.substr(0, space))) continue;
        Route r;
        r.key    = key;
        r.method = key.substr(0, space);
        const std::string path = key.substr(space + 1);
        std::vector<std::string_view> raw;
        if (!split_address(path, raw)) bad("catalog key " + key + " has no usable path");
        for (const auto& p : raw) r.parts.emplace_back(p);
        if (!v.is_object()) bad("catalog entry " + key + " is not an object");
        r.status = v.value("status", std::string{});
        r.reason = v.value("reason", std::string{});
        r.acts   = acting.count(key) > 0;
        m.routes_.push_back(std::move(r));
    }

    // The show settings a client may read and write by key.
    if (const auto st = j.find("settings"); st != j.end()) {
        if (!st->is_object()) bad("settings is not an object");
        for (const auto& [key, v] : st->items()) {
            const std::string where = "setting " + key;
            if (!v.is_object()) bad(where + " is not an object");
            Setting x;
            x.key  = key;
            x.type = text_of(v, "type", where, true);
            if (x.type != "bool" && x.type != "enum" && x.type != "int" && x.type != "string" && x.type != "object")
                bad(where + " has type \"" + x.type + "\", which this build doesn't know");
            if (const auto vals = v.find("values"); vals != v.end()) {
                if (!vals->is_array()) bad(where + "'s values is not a list");
                for (const auto& e : *vals) {
                    if (!e.is_string()) bad(where + " has a value that is not a string");
                    x.values.push_back(e.get<std::string>());
                }
            }
            if (x.type == "enum" && x.values.empty()) bad(where + " is an enum without values");
            x.nullable = v.value("nullable", false);
            x.writable = v.value("writable", true);
            m.settings_.push_back(std::move(x));
        }
    }
    return m;
}

const Setting* AddressMap::setting(std::string_view key) const {
    for (const auto& s : settings_)
        if (s.key == key) return &s;
    return nullptr;
}

const AddressMap& AddressMap::embedded() {
    static const AddressMap map =
        parse(std::string_view{reinterpret_cast<const char*>(kOscMapJson), kOscMapJsonSize});
    return map;
}

const AddressMap::Placeholder* AddressMap::placeholder(std::string_view name) const {
    for (const auto& p : placeholders_)
        if (p.name == name) return &p;
    return nullptr;
}

bool AddressMap::accepts(std::string_view name, std::string_view part) const {
    const Placeholder* p = placeholder(name);
    if (!p || part.empty()) return false;
    if (p->rest) return true;
    // Bounded, so no address can make the regex engine recurse deeply.
    if (part.size() > liveplay::osc::kMaxPartLength) return false;
    return std::regex_match(part.data(), part.data() + part.size(), p->re);
}

bool AddressMap::matches(const Address& a, const std::vector<std::string_view>& parts, Match* out) const {
    const auto& tp = a.parts;
    if (tp.empty()) return false;
    const Placeholder* last = tp.back().placeholder ? placeholder(tp.back().text) : nullptr;
    const bool rest = last && last->rest;
    if (rest ? parts.size() < tp.size() : parts.size() != tp.size()) return false;
    // Literal parts first: they rule out almost every entry at once.
    for (std::size_t k = 0; k < tp.size(); ++k)
        if (!tp[k].placeholder && tp[k].text != parts[k]) return false;
    Match m;
    m.address = &a;
    for (std::size_t k = 0; k < tp.size(); ++k) {
        if (!tp[k].placeholder) continue;
        if (rest && k + 1 == tp.size()) {
            std::string joined;
            for (std::size_t r = k; r < parts.size(); ++r) {
                if (r > k) joined += '/';
                joined += parts[r];
            }
            m.bound.emplace_back(tp[k].text, std::move(joined));
            continue;
        }
        if (!accepts(tp[k].text, parts[k])) return false;
        m.bound.emplace_back(tp[k].text, std::string{parts[k]});
    }
    if (out) *out = std::move(m);
    return true;
}

std::optional<AddressMap::Match> AddressMap::find(std::string_view osc_address) const {
    std::vector<std::string_view> parts;
    if (!split_address(osc_address, parts)) return std::nullopt;
    Match m;
    for (const auto& a : addresses_)
        if (matches(a, parts, &m)) return m;
    return std::nullopt;
}

bool AddressMap::could_match(std::string_view pattern, const Address& a) {
    const auto segs = pattern_segments(pattern);
    if (!segs) return false;
    // A rest placeholder only ends the addresses LivePlay sends, never one a
    // pattern may reach.
    for (const auto& p : a.parts)
        if (p.placeholder && p.text == "<address>") return false;
    const auto part_ok = [](const Seg& s, const Part& p) {
        return p.placeholder || liveplay::osc::match_part(s.text, p.text);
    };
    const std::size_t G = segs->size();
    const std::size_t P = a.parts.size();
    const std::size_t W = P + 1;
    // ok[i][j]: segments i.. match template parts j.., as Pattern::matches.
    std::vector<char> ok((G + 1) * W, 0);
    ok[G * W + P] = 1;
    for (std::size_t i = G; i-- > 0;) {
        const Seg& s = (*segs)[i];
        for (std::size_t j = P + 1; j-- > 0;) {
            bool v;
            if (s.any) v = ok[(i + 1) * W + j] || (j < P && ok[i * W + j + 1]);
            else v = j < P && ok[(i + 1) * W + j + 1] && part_ok(s, a.parts[j]);
            ok[i * W + j] = v ? 1 : 0;
        }
    }
    return ok[0] != 0;
}

std::vector<std::string> AddressMap::handlers() const {
    std::set<std::string> names;
    for (const auto& a : addresses_) names.insert(a.handler);
    return {names.begin(), names.end()};
}

} // namespace liveplay::plugins::osc

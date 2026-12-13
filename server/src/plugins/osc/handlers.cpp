// =============================================================================
// plugins/osc/handlers.cpp — see handlers.hpp
// =============================================================================
#include "handlers.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <set>

namespace liveplay::plugins::osc {

namespace {

// The API's own words for a refusal: REST answers {"error": …}, a WebSocket
// command {"type": "error", "message": …}.
std::string api_words(const ApiResponse& r) {
    if (r.body.is_object())
        for (const char* key : {"error", "message"})
            if (const auto it = r.body.find(key); it != r.body.end() && it->is_string() && !it->get<std::string>().empty())
                return it->get<std::string>();
    return {};
}

} // namespace

Outcome Outcome::ok(nlohmann::json data) {
    Outcome o;
    o.data = std::move(data);
    return o;
}

Outcome Outcome::error(std::string message, int http) {
    Outcome o;
    o.status  = Status::error;
    o.message = std::move(message);
    o.http    = http;
    return o;
}

Outcome Outcome::denied(std::string message) {
    Outcome o;
    o.status  = Status::denied;
    o.message = std::move(message);
    return o;
}

Outcome from_api(const ApiResponse& r) {
    if (r.status >= 200 && r.status < 300) return Outcome::ok(r.body);
    if (r.status == 0)
        // Never retried (it may have run): the operator decides.
        return Outcome::error("LivePlay didn't answer, so this may or may not have happened: " + r.error);
    std::string words = api_words(r);
    if (r.status == 401 || r.status == 403) {
        Outcome o = Outcome::denied(words.empty() ? std::format("LivePlay refused it (HTTP {})", r.status)
                                                  : std::move(words));
        o.http = r.status;
        return o;
    }
    return Outcome::error(words.empty() ? std::format("LivePlay answered HTTP {}", r.status) : std::move(words),
                          r.status);
}

std::string labelled(std::string_view label, std::string_view message) {
    if (label.empty() || message.starts_with(label)) return std::string{message};
    return std::format("{}: {}", label, message);
}

std::optional<nlohmann::json> fade_body(const Parsed& args, bool cut, std::string& why) {
    if (cut) return nlohmann::json{{"fade_ms", 0}};
    const Param* fade = args.param("fade");
    if (!fade) return nlohmann::json::object();
    if (fade->number < 0) {
        why = "fade is in seconds, 0 or more";
        return std::nullopt;
    }
    // Seconds to the API's whole milliseconds; a fade longer than an int
    // holds is as good as forever.
    const double ms = std::min(std::round(fade->number * 1000.0),
                               static_cast<double>(std::numeric_limits<std::int32_t>::max()));
    return nlohmann::json{{"fade_ms", static_cast<long long>(ms)}};
}

bool path_safe(std::string_view uuid) {
    if (uuid.empty()) return false;
    return std::all_of(uuid.begin(), uuid.end(), [](char c) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return true;
        // RFC 3986 pchar, less '%': unreserved, the sub-delims, ':' and '@'.
        return std::string_view{"-._~!$&'()+;=:@*,"}.find(c) != std::string_view::npos;
    });
}

std::optional<std::string> cue_of(const Call& c, std::string& why) {
    const Target& t = c.target;
    if (!t.item_uuid.empty()) return t.item_uuid;
    if (const auto u = t.value("<uuid>"); !u.empty()) return u;
    if (const auto n = t.value("<cue>"); !n.empty()) return c.show.cue_uuid(n, why);
    if (t.slot || !t.value("<slot>").empty() || !t.value("<p.c>").empty() || !t.value("<p>").empty()) {
        const auto slot = c.show.cart_slot(t, why);
        if (!slot) return std::nullopt;
        return c.show.cart_item(*slot, t.label, why);
    }
    why = "this address names no cue";
    return std::nullopt;
}

Value Value::of(liveplay::osc::Arg a) {
    Value v;
    v.arg = std::move(a);
    return v;
}

Value Value::none(std::string why) {
    Value v;
    v.why    = std::move(why);
    v.absent = true;
    return v;
}

Value Value::fail(std::string why) {
    Value v;
    v.why = std::move(why);
    return v;
}

Value real_value(double v) { return Value::of(liveplay::osc::Arg::real(static_cast<float>(v))); }

Value int_value(long long v) {
    // A value past an int32 is sent as the int64 OSC has for it.
    if (v < std::numeric_limits<std::int32_t>::min() || v > std::numeric_limits<std::int32_t>::max())
        return Value::of(liveplay::osc::Arg::int64(v));
    return Value::of(liveplay::osc::Arg::integer(static_cast<std::int32_t>(v)));
}

Value bool_value(bool v) { return Value::of(liveplay::osc::Arg::integer(v ? 1 : 0)); }

Value text_value(std::string v) { return Value::of(liveplay::osc::Arg::string(std::move(v))); }

Value json_value(const nlohmann::json& v, std::string_view type) {
    if (v.is_null()) return Value::of(liveplay::osc::Arg::nil());
    if (v.is_boolean()) return bool_value(v.get<bool>());
    if (v.is_number()) {
        const double d = v.get<double>();
        if (!std::isfinite(d)) return Value::of(liveplay::osc::Arg::nil());
        if (type == "int" || (type == "any" && v.is_number_integer()))
            return int_value(static_cast<long long>(std::clamp(std::trunc(d), -9.2e18, 9.2e18)));
        if (type == "bool") return bool_value(d != 0);
        return real_value(d);
    }
    if (v.is_string()) return text_value(v.get<std::string>());
    return text_value(v.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

std::optional<nlohmann::json> coerce(std::string_view type, const std::vector<std::string>& values, bool nullable,
                                     const liveplay::osc::Arg& v, std::string& why) {
    if (v.type == 'N') {
        if (nullable || type == "any") return nlohmann::json(nullptr);
        why = std::format("this takes {}; found N", type == "bool" ? "a boolean" : "a value");
        return std::nullopt;
    }
    if (type == "float" || type == "int") {
        const auto n = as_number(v);
        if (!n) {
            why = std::format("this takes {}; found {}", type == "int" ? "a whole number" : "a number", describe(v));
            return std::nullopt;
        }
        if (type == "int") {
            if (*n != std::floor(*n) || std::abs(*n) > 9.0e15) {
                why = std::format("this takes a whole number; found {}", describe(v));
                return std::nullopt;
            }
            return nlohmann::json(static_cast<long long>(*n));
        }
        return nlohmann::json(*n);
    }
    if (type == "bool") {
        const auto b = as_bool(v);
        if (!b) {
            why = std::format("this takes 1 or 0 (T, F, on, off…); found {}", describe(v));
            return std::nullopt;
        }
        return nlohmann::json(*b);
    }
    if (type == "string" || type == "enum") {
        const auto t = as_text(v);
        if (!t) {
            why = std::format("this takes a string; found {}", describe(v));
            return std::nullopt;
        }
        if (type == "enum" && std::find(values.begin(), values.end(), *t) == values.end()) {
            std::string list;
            for (const auto& e : values) list += (list.empty() ? "" : ", ") + e;
            why = std::format("\"{}\" isn't one of {}", *t, list);
            return std::nullopt;
        }
        // An empty string stands for none where the API has null.
        if (nullable && t->empty()) return nlohmann::json(nullptr);
        return nlohmann::json(*t);
    }
    if (type == "object") {
        const auto t = as_text(v);
        nlohmann::json j;
        if (t) j = nlohmann::json::parse(*t, nullptr, false);
        if (!t || j.is_discarded() || !j.is_object()) {
            why = std::format("this takes a JSON object as a string; found {}", t ? "text that isn't one" : describe(v));
            return std::nullopt;
        }
        return j;
    }
    // "any": what was sent, as JSON. The Writer makes it what it must be.
    if (const auto n = as_number(v)) return nlohmann::json(*n);
    if (v.type == 'T' || v.type == 'F') return nlohmann::json(v.type == 'T');
    if (const auto t = as_text(v)) return nlohmann::json(*t);
    why = std::format("this takes a number, a string or T/F; found {}", describe(v));
    return std::nullopt;
}

std::optional<nlohmann::json> coerce(const Address& a, const liveplay::osc::Arg& v, std::string& why) {
    std::vector<std::string> values;
    if (const auto it = a.entry.find("values"); it != a.entry.end() && it->is_array())
        for (const auto& e : *it)
            if (e.is_string()) values.push_back(e.get<std::string>());
    return coerce(a.entry.value("type", std::string{"any"}), values, false, v, why);
}

const std::string& answer_address(const Call& c) {
    return c.target.address.empty() ? c.message.address : c.target.address;
}

bool boolean_leaf(const AddressMap& map, const Address& a, const Target& t) {
    if (a.kind != Kind::leaf) return false;
    if (a.entry.value("type", std::string{}) == "bool") return true;
    if (a.has("<key>"))
        if (const Setting* s = map.setting(t.value("<key>"))) return s->type == "bool";
    return false;
}

liveplay::osc::Message as_booleans(liveplay::osc::Message m, bool tf) {
    if (tf && m.args.size() == 1 && m.args[0].type == 'i') m.args[0] = liveplay::osc::Arg::boolean(m.args[0].i != 0);
    return m;
}

std::string text_of(const nlohmann::json& j, const char* key) {
    if (!j.is_object()) return {};
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

Handler leaf(Reader read, Writer write) {
    return [read = std::move(read), write = std::move(write)](const Call& c) -> Outcome {
        const auto& args = c.message.args;
        const std::string& at = answer_address(c);
        if (args.size() > 1)
            return Outcome::error(std::format("{} takes no argument (to read it) or one (to write it); it was sent {}",
                                              at, args.size()));
        // A write reads back the thing it wrote, even when the write renumbered
        // it: /liveplay/bus/3/number 7 answers 7 on the address it was sent.
        Target written = c.target;
        if (args.size() == 1) {
            if (!c.address.writable) return Outcome::error(at + " is read-only");
            if (c.address.entry.value("continuous", false))
                return Outcome::error(std::format("LivePlay's OSC interface doesn't write {} yet: continuous "
                                                  "controls come with WP9 (read it with no argument)",
                                                  at));
            if (!write) return Outcome::error(at + " is read-only");
            std::string why;
            const auto v = coerce(c.address, args.front(), why);
            if (!v) return Outcome::error(std::format("{}: {}", at, why));
            if (written.bus_id.empty() && !written.value("<bus>").empty()) {
                const auto id = c.show.bus_id(written.value("<bus>"), why);
                if (!id) return Outcome::error(why);
                written.bus_id = *id;
            }
            Outcome done = write(c, *v);
            if (!done.good()) return done;
            // What the write changed is read again, as LivePlay now has it.
            c.show.forget();
        }
        const Call again{c.map, c.who, c.address, c.message, c.args, written, c.api, c.show};
        Value v = read(again);
        if (!v.arg) {
            Outcome o = Outcome::error(v.why);
            o.absent  = v.absent;
            return o;
        }
        Outcome o;
        o.answer = liveplay::osc::Message{at, {std::move(*v.arg)}};
        return o;
    };
}

HandlerTable handler_table() {
    HandlerTable t;
    add_transport_handlers(t);
    add_cue_handlers(t);
    add_cart_handlers(t);
    add_master_handlers(t);
    add_bus_handlers(t);
    add_project_handlers(t);
    add_tunnel_handler(t);
    add_query_handlers(t);
    add_later_handlers(t);
    return t;
}

std::string handler_disagreement(const AddressMap& map, const HandlerTable& table,
                                 const std::vector<std::string_view>& own) {
    std::set<std::string, std::less<>> built;
    for (const auto& [name, fn] : table) built.insert(name);
    for (const auto name : own) built.insert(std::string{name});
    const auto named = map.handlers();
    std::string missing, unused;
    for (const auto& n : named)
        if (!built.contains(n)) missing += (missing.empty() ? "" : ", ") + n;
    for (const auto& n : built)
        if (!std::binary_search(named.begin(), named.end(), n)) unused += (unused.empty() ? "" : ", ") + n;
    std::string out;
    if (!missing.empty()) out = "osc.json names handlers this build lacks: " + missing;
    if (!unused.empty()) out += (out.empty() ? "" : "; ") + std::string{"this build has handlers osc.json doesn't name: "} + unused;
    return out;
}

} // namespace liveplay::plugins::osc
